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

#include <glib.h>
#include <glib-unix.h>
#include <wayland-client-core.h>
#ifdef SWELL_RUNTIME_IMPORTS
#include <wlclient-imports.h>
#endif
#include <wayland-client.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <cairo-xcb.h>
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <drm_fourcc.h>
#include <X11/Xlib.h>
#include <X11/cursorfont.h>
#include <X11/extensions/recordconst.h>
#include <xcb/composite.h>
#include <xcb/damage.h>
#include <xcb/dri3.h>
#include <xcb/randr.h>
#include <xcb/record.h>
#include <xcb/res.h>
#include <xcb/shape.h>
#include <xcb/sync.h>
#include <xcb/xcb_ewmh.h>
#include <xcb/xcb_icccm.h>
#include <xcb/xcb_image.h>
#include <xcb/xcb_keysyms.h>
#include <xcb/xcb_renderutil.h>
#include <xcb/xcbext.h>
#include <xcb/xfixes.h>
#include <xcb/xinput.h>
#define explicit explicit_
#include <xcb/xkb.h>
#undef explicit
#include <xcb/xtest.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "swell-xwayland-bridge.h"
#include "swell-wayland.h"
#ifdef SWELL_WAYLAND_VST3
#include "swell-vst3-wayland.h"
#endif
#include "swell-internal.h"
#include "../assocarray.h"
#include "../wdlstring.h"
#include "../mutex.h"

#ifdef SWELL_RUNTIME_IMPORTS
#include <wayland-imports.h>
#define SWELL_DEFINE_IMPORTS
#include <xwayland-imports.h>
#undef SWELL_DEFINE_IMPORTS
#endif
static inline xcb_screen_t *swell_xcb_screen(xcb_connection_t *connection)
{
  return xcb_setup_roots_iterator(xcb_get_setup(connection)).data;
}

static inline void swell_xcb_sync(xcb_connection_t *connection)
{
  free(xcb_get_input_focus_reply(connection, xcb_get_input_focus(connection), NULL));
}

static inline bool swell_xcb_translate(xcb_connection_t *connection, xcb_window_t source,
    xcb_window_t destination, int x, int y, int *out_x, int *out_y)
{
  xcb_translate_coordinates_reply_t *reply = xcb_translate_coordinates_reply(
      connection, xcb_translate_coordinates(connection, source, destination, x, y), NULL);
  if (!reply) return false;
  *out_x = reply->dst_x;
  *out_y = reply->dst_y;
  const bool same_screen = reply->same_screen;
  free(reply);
  return same_screen;
}

static xcb_window_t child_at(xcb_connection_t *connection, xcb_window_t source,
    xcb_window_t window, POINT point)
{
  xcb_translate_coordinates_reply_t *reply = xcb_translate_coordinates_reply(connection,
      xcb_translate_coordinates(connection, source, window, point.x, point.y), NULL);
  const xcb_window_t child = reply ? reply->child : XCB_NONE;
  free(reply);
  return child;
}

static inline void swell_xcb_raise(xcb_connection_t *connection, xcb_window_t window)
{
  const uint32_t above = XCB_STACK_MODE_ABOVE;
  xcb_configure_window(connection, window, XCB_CONFIG_WINDOW_STACK_MODE, &above);
}

static inline void swell_xcb_move_resize(
    xcb_connection_t *connection, xcb_window_t window, int x, int y, int width, int height)
{
  const uint32_t values[] = {(uint32_t)x, (uint32_t)y, (uint32_t)width, (uint32_t)height};
  xcb_configure_window(connection, window,
      XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, values);
}

#ifdef _DEBUG
#define DEBUG_PRINT(...) fprintf(stderr, __VA_ARGS__)
#else
#define DEBUG_PRINT(...) ((void)0)
#endif

struct WaylandOutput
{
  uint32_t object, global, xdg = 0, version = 0;
  int integer_scale = 1, width = 0, height = 0, refresh = 0, transform = 0, scale = 0;
  RECT logical = {}, sent = {};
  bool wl_pending = false, xdg_pending = false;
  WaylandOutput(uint32_t id, uint32_t name) : object(id), global(name) {}

  void send_geometry(WDL_TypedBuf<uint32_t> &events, int desktop_scale, POINT origin, uint32_t done)
  {
    if (!xdg || !scale || wl_pending || xdg_pending) return;
    const RECT r = {swell_wayland_pixels(logical.left - origin.x, desktop_scale),
        swell_wayland_pixels(logical.top - origin.y, desktop_scale),
        swell_wayland_pixels(logical.right - origin.x, desktop_scale),
        swell_wayland_pixels(logical.bottom - origin.y, desktop_scale)};
    if (!memcmp(&sent, &r, sizeof(r))) return;
    sent = r;
    const uint32_t geometry[] = {xdg, 16u << 16, (uint32_t)r.left, (uint32_t)r.top,
        xdg, (16u << 16) | 1, (uint32_t)(r.right - r.left), (uint32_t)(r.bottom - r.top)};
    events.Add(geometry, 8);
    if (version < 3 && done != xdg)
    {
      const uint32_t xdg_done[] = {xdg, (8u << 16) | 2};
      events.Add(xdg_done, 2);
    }
    if (done != object)
    {
      const uint32_t wl_done[] = {object, (8u << 16) | WL_OUTPUT_DONE};
      events.Add(wl_done, 2);
    }
  }
};

struct WaylandConnection
{
  wl_display *display;
  int socket;
  WDL_Mutex mutex;
  WDL_PtrSet<uint32_t> registries, seats, frame_callbacks;
  WDL_IntKeyedArray<uint32_t> output_managers;
  WDL_PtrList<WaylandOutput> outputs;
  int refs = 1;
  void retain() { wdl_atomic_incr(&refs); }
  void release()
  {
    if (!wdl_atomic_decr(&refs)) delete this;
  }

  WaylandConnection(wl_display *d, int fd) : display(d), socket(fd) {}
  ~WaylandConnection()
  {
    close(socket);
    wl_display_disconnect(display);
    outputs.Empty(true);
  }

  void stop()
  {
    shutdown(socket, SHUT_RDWR);
    shutdown(wl_display_get_fd(display), SHUT_RDWR);
  }
};

struct WaylandMessage
{
  uint32_t header[2];
  WDL_TypedBuf<uint32_t> body;
  WDL_TypedBuf<int> fds;

  ~WaylandMessage() { close_fds(); }

  const char *registry_interface(int trailing_words) const
  {
    const int words = body.GetSize() - 2 - trailing_words;
    if (words <= 0) return NULL;
    const uint32_t length = body.Get()[1];
    if (!length || (length - 1) / 4 != (uint32_t)(words - 1)) return NULL;
    const char *name = (const char *)(body.Get() + 2);
    return memchr(name, 0, length) == name + length - 1 ? name : NULL;
  }

  void close_fds()
  {
    for (int fd : fds) close(fd);
    fds.Resize(0);
  }

  bool read_bytes(int socket, void *data, size_t size)
  {
    while (size)
    {
      union
      {
        cmsghdr align;
        char data[CMSG_SPACE(28 * sizeof(int))];
      } control;
      iovec iov = {data, size};
      msghdr msg = {};
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      msg.msg_control = control.data;
      msg.msg_controllen = sizeof(control.data);
      ssize_t received = recvmsg(socket, &msg, MSG_CMSG_CLOEXEC);
      if (received < 0 && errno == EINTR) continue;
      if (received <= 0) return false;
      bool good = !(msg.msg_flags & MSG_CTRUNC);
      for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg))
      {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) continue;
        const int *received_fds = (const int *)CMSG_DATA(cmsg);
        const size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        if (count && (!good || !fds.Add(received_fds, count)))
        {
          for (size_t i = 0; i < count; ++i) close(received_fds[i]);
          good = false;
        }
      }
      if (!good) return false;
      data = (char *)data + received;
      size -= received;
    }
    return true;
  }

  bool read(int socket)
  {
    if (!read_bytes(socket, header, sizeof(header))) return false;
    const size_t size = header[1] >> 16;
    if (size < sizeof(header) || size % 4) return false;
    const int words = (size - sizeof(header)) / sizeof(uint32_t);
    if (words && !body.ResizeOK(words)) return false;
    if (!words) body.Resize(0);
    return read_bytes(socket, body.Get(), size - sizeof(header));
  }

  bool write_bytes(int socket, const void *data, size_t size)
  {
    while (size)
    {
      iovec iov = {(void *)data, size};
      msghdr msg = {};
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      WDL_TypedBuf<char> control;
      if (fds.GetSize())
      {
        if (!control.ResizeOK(CMSG_SPACE(fds.GetSize() * sizeof(int)))) return false;
        msg.msg_control = control.Get();
        msg.msg_controllen = control.GetSize();
        cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(fds.GetSize() * sizeof(int));
        memcpy(CMSG_DATA(cmsg), fds.Get(), fds.GetSize() * sizeof(int));
      }
      ssize_t sent = sendmsg(socket, &msg, MSG_NOSIGNAL);
      if (sent < 0 && errno == EINTR) continue;
      if (sent <= 0) return false;
      close_fds();
      data = (const char *)data + sent;
      size -= sent;
    }
    return true;
  }

  bool write(int socket)
  {
    return write_bytes(socket, header, sizeof(header)) &&
           write_bytes(socket, body.Get(), body.GetSize() * sizeof(uint32_t));
  }
};

static void relay_wayland(WaylandConnection *connection, bool from_server)
{
  const int server = wl_display_get_fd(connection->display);
  const int source = from_server ? server : connection->socket;
  const int destination = from_server ? connection->socket : server;
  WaylandMessage message;
  WDL_PtrSet<uint64_t> hidden_globals;
  WDL_PtrSet<uint32_t> surfaces;
  uint32_t compositor = 0;
  WDL_TypedBuf<uint32_t> updates, frame_events;
  bool has_viewporter = false, has_fractional_scale = false;
  gint64 frame_time = 0;
  for (;;)
  {
    if (frame_events.GetSize())
    {
      const gint64 remaining = frame_time - g_get_monotonic_time();
      if (remaining <= 0)
      {
        if (!message.write_bytes(destination, frame_events.Get(), frame_events.GetSize() * sizeof(uint32_t))) break;
        frame_events.Resize(0, false);
      }
      else
      {
        pollfd pfd = {source, POLLIN, 0};
        const int result = poll(&pfd, 1, (remaining + 999) / 1000);
        if (!result || (result < 0 && errno == EINTR)) continue;
        if (result < 0) break;
      }
    }
    if (!message.read(source)) break;
    const uint32_t object = message.header[0], opcode = message.header[1] & 0xffff;
    bool is_registry, skip = false, update_outputs = false;
    const char *interface = NULL;
    updates.Resize(0);
    {
      WDL_MutexLock lock(&connection->mutex);
      if (!from_server && object == 1 && opcode == WL_DISPLAY_GET_REGISTRY && message.body.GetSize() == 1)
        connection->registries.Insert(message.body.Get()[0]);
      is_registry = connection->registries.Get(object) != 0;
      if (is_registry && opcode == (from_server ? WL_REGISTRY_GLOBAL : WL_REGISTRY_BIND))
        interface = message.registry_interface(from_server ? 1 : 2);

      /* This is a bit of a nastypoo hack to work around the lack of
       * https://gitlab.freedesktop.org/xorg/xserver/-/commit/0ca92fb4be5bdefcb70edfece31b35d1ae79eb85
       * in Ubuntu 26.04 LTS. Until that's backported, we accept this grossness. */
      if (!from_server && interface)
      {
        const int n = message.body.GetSize();
        const uint32_t id = message.body.Get()[n - 1];
        if (!strcmp(interface, "wl_seat")) connection->seats.Insert(id);
        else if (!strcmp(interface, "wl_output"))
          connection->outputs.Add(new WaylandOutput(id, message.body.Get()[0]));
        else if (!strcmp(interface, "zxdg_output_manager_v1"))
          connection->output_managers.Insert(id, message.body.Get()[n - 2]);
      }
      if (from_server && connection->seats.Get(object) && opcode == WL_SEAT_CAPABILITIES &&
          message.body.GetSize() == 1)
        message.body.Get()[0] &= ~WL_SEAT_CAPABILITY_POINTER;
      if (!from_server && opcode == 1 && message.body.GetSize() == 2)
        if (const uint32_t version = connection->output_managers.Get(object))
          for (WaylandOutput *output : connection->outputs)
            if (output->object == message.body.Get()[1])
            {
              output->xdg = message.body.Get()[0];
              output->version = version;
              output->logical = output->sent = {};
              output->scale = 0;
              output->xdg_pending = true;
            }
      if (from_server)
        for (WaylandOutput *output : connection->outputs)
        {
          if (object == output->object)
          {
            output->wl_pending = opcode != WL_OUTPUT_DONE;
            if (opcode == WL_OUTPUT_SCALE && message.body.GetSize() == 1)
              output->integer_scale = wdl_clamp((int)message.body.Get()[0], 1, SWELL_WAYLAND_MAX_INTEGER_SCALE);
            else if (opcode == WL_OUTPUT_MODE && message.body.GetSize() == 4 &&
                (message.body.Get()[0] & WL_OUTPUT_MODE_CURRENT))
            {
              output->width = message.body.Get()[1];
              output->height = message.body.Get()[2];
              output->refresh = (int)message.body.Get()[3];
            }
            else if (opcode == WL_OUTPUT_GEOMETRY && message.body.GetSize() >= 8)
              output->transform = message.body.Get()[message.body.GetSize() - 1];
            if (opcode != WL_OUTPUT_DONE) break;
            if (output->version >= 3) output->xdg_pending = false;
          }
          else if (object == output->xdg)
          {
            if (opcode <= 1 && message.body.GetSize() == 2)
            {
              RECT &r = output->logical;
              const int x = (int)message.body.Get()[0], y = (int)message.body.Get()[1];
              if (opcode == 0)
                OffsetRect(&r, x - r.left, y - r.top);
              else
              {
                r.right = r.left + x;
                r.bottom = r.top + y;
              }
              output->xdg_pending = true;
              skip = true;
            }
            if (opcode != 2 || output->version >= 3) break;
            output->xdg_pending = false;
          }
          else continue;
          const int width = output->logical.right - output->logical.left;
          if (output->xdg && !output->wl_pending && !output->xdg_pending && width > 0)
          {
            output->scale = swell_wayland_output_scale(output->transform & 1 ? output->height : output->width,
                has_viewporter && has_fractional_scale ? width : 0, output->integer_scale);
            update_outputs = true;
          }
          break;
        }
      const bool deleted = from_server && object == 1 && opcode == WL_DISPLAY_DELETE_ID;
      const bool removed = from_server && is_registry && opcode == WL_REGISTRY_GLOBAL_REMOVE;
      if (from_server && opcode == WL_CALLBACK_DONE && connection->frame_callbacks.Get(object)) continue;
      if ((deleted || removed) && message.body.GetSize() == 1)
      {
        const uint32_t id = message.body.Get()[0];
        if (deleted)
        {
          if (connection->frame_callbacks.Get(id))
          {
            connection->frame_callbacks.Delete(id);
            if (!frame_events.GetSize())
            {
              int refresh = 0;
              for (WaylandOutput *output : connection->outputs) refresh = wdl_max(refresh, output->refresh);
              const int interval = wdl_max(1, 1000 * G_USEC_PER_SEC / (refresh ? refresh : 60000));
              const gint64 now = g_get_monotonic_time();
              frame_time = now + interval - now % interval;
            }
            const uint32_t reply[] = {id, (12u << 16) | WL_CALLBACK_DONE, (uint32_t)(frame_time / 1000),
                1, (12u << 16) | WL_DISPLAY_DELETE_ID, id};
            if (!frame_events.Add(reply, 6)) break;
            continue;
          }
          connection->seats.Delete(id);
          connection->output_managers.Delete(id);
        }
        for (int i = connection->outputs.GetSize() - 1; i >= 0; --i)
        {
          WaylandOutput *output = connection->outputs.Get(i);
          if (id == (removed ? output->global : output->object))
          {
            connection->outputs.Delete(i, true);
            update_outputs = true;
          }
          else if (deleted && id == output->xdg)
          {
            output->xdg = 0;
            output->scale = 0;
            update_outputs = true;
          }
        }
      }
      if (update_outputs)
      {
        int scale = SWELL_WAYLAND_SCALE_ONE;
        POINT origin = {};
        for (WaylandOutput *output : connection->outputs)
          if (output->scale)
          {
            scale = wdl_max(scale, output->scale);
            origin.x = wdl_min(origin.x, output->logical.left);
            origin.y = wdl_min(origin.y, output->logical.top);
          }
        for (WaylandOutput *output : connection->outputs) output->send_geometry(updates, scale, origin, object);
      }
    }
    if (skip) continue;
    if (!from_server)
    {
      if (interface && !strcmp(interface, "wl_compositor"))
        compositor = message.body.Get()[message.body.GetSize() - 1];
      else if (object == compositor && opcode == WL_COMPOSITOR_CREATE_SURFACE && message.body.GetSize() == 1)
        surfaces.Insert(message.body.Get()[0]);
      else if (opcode == WL_SURFACE_DESTROY && !message.body.GetSize())
        surfaces.Delete(object);
      else if (opcode == WL_SURFACE_FRAME && message.body.GetSize() == 1 && surfaces.Get(object))
      {
        WDL_MutexLock lock(&connection->mutex);
        connection->frame_callbacks.Insert(message.body.Get()[0]);
        message.header[0] = 1;
        message.header[1] = (message.header[1] & 0xffff0000u) | WL_DISPLAY_SYNC;
      }
    }
    if (from_server && is_registry)
    {
      if (interface)
      {
        if (!strcmp(interface, "wp_viewporter")) has_viewporter = true;
        else if (!strcmp(interface, "wp_fractional_scale_manager_v1")) has_fractional_scale = true;
        else if (!strcmp(interface, "xwayland_shell_v1"))
        {
          hidden_globals.Insert((uint64_t)object << 32 | message.body.Get()[0]);
          continue;
        }
      }
      else if (opcode == WL_REGISTRY_GLOBAL_REMOVE && message.body.GetSize() == 1)
      {
        const uint64_t key = (uint64_t)object << 32 | message.body.Get()[0];
        if (hidden_globals.Get(key))
        {
          hidden_globals.Delete(key);
          continue;
        }
      }
    }
    if (updates.GetSize() &&
        !message.write_bytes(destination, updates.Get(), updates.GetSize() * sizeof(uint32_t))) break;
    if (!message.write(destination)) break;
  }
  connection->stop();
  connection->release();
}

static gpointer relay_to_server(gpointer data)
{
  relay_wayland((WaylandConnection *)data, false);
  return NULL;
}

static gpointer relay_from_server(gpointer data)
{
  relay_wayland((WaylandConnection *)data, true);
  return NULL;
}

#define XW_READY_FD 5
#define XW_ABSTRACT_FD 6
#define XW_FILE_FD 7
#define XW_LOCK_FD 8

static int bind_xwayland_socket(int fd, const char *path, bool abstract)
{
  sockaddr_un address = {};
  address.sun_family = AF_UNIX;
  const size_t length = strlen(path);
  if (length >= sizeof(address.sun_path)) return -ENAMETOOLONG;
  memcpy(address.sun_path + (abstract ? 1 : 0), path, length);
  return bind(fd, (const sockaddr *)&address, offsetof(sockaddr_un, sun_path) + 1 + length) < 0 ? -errno : 0;
}

struct XWaylandFile
{
  char path[sizeof(sockaddr_un::sun_path) + sizeof("-lock")], backing[sizeof(path)];
  struct stat info;

  void set(const char *dir, const char *prefix, int number, const char *suffix)
  {
    const int len = snprintf(path, sizeof(path), "%s/%s%d%s", dir, prefix, number, suffix);
    snprintf(backing, sizeof(backing), "%s/.swell%d%s", dir, number, suffix);
    if (len < 0 || (size_t)len >= (*suffix ? sizeof(path) : sizeof(sockaddr_un::sun_path))) path[0] = 0;
  }

  bool matches(const char *name) const
  {
    struct stat st;
    return !lstat(name, &st) && info.st_dev == st.st_dev && info.st_ino == st.st_ino;
  }

  int check_owner()
  {
    if (lstat(path, &info) < 0) return errno == ENOENT ? 0 : -errno;
    return info.st_uid == geteuid() && matches(backing) ? 0 : -EADDRINUSE;
  }

  void remove() const
  {
    if (matches(path)) unlink(path);
    if (matches(backing)) unlink(backing);
  }
};

struct XWaylandSocket
{
  pid_t parent;
  int control;
  char name[32];
  XWaylandFile lock, file, fallback;
  bool reclaim;
};

static int lock_xwayland_display(XWaylandFile &lock, pid_t parent, int &fd, bool &reclaim)
{
  int err = lock.check_owner();
  if (err) return err;
  fd = open(lock.backing, O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644);
  if (fd < 0)
  {
    err = -errno;
    return !lstat(lock.backing, &lock.info) ? -EADDRINUSE : err;
  }
  if (fstat(fd, &lock.info) < 0) return -errno;
  if (!S_ISREG(lock.info.st_mode) || lock.info.st_uid != geteuid() ||
      flock(fd, LOCK_EX | LOCK_NB) < 0 || !lock.matches(lock.backing)) return -EADDRINUSE;
  reclaim = lock.matches(lock.path);
  if (lock.info.st_size > 11 || lock.info.st_nlink != (reclaim ? 2 : 1)) return -EADDRINUSE;
  char buf[12] = {};
  if (lock.info.st_size || reclaim)
  {
    if (pread(fd, buf, 11, 0) != 11) return -EADDRINUSE;
    char *end;
    errno = 0;
    const long pid = strtol(buf, &end, 10);
    if (end != buf + 10 || *end != '\n' || errno == ERANGE || pid <= 0 || pid > INT_MAX) return -EADDRINUSE;
    if (pid != parent && (!kill((pid_t)pid, 0) || errno != ESRCH)) return -EADDRINUSE;
  }
  const int size = snprintf(buf, sizeof(buf), "%10ld\n", (long)parent);
  if (pwrite(fd, buf, size, 0) != size) err = -EIO;
  else if (!reclaim && link(lock.backing, lock.path) < 0) err = errno == EEXIST ? -EADDRINUSE : -errno;
  if (err) lock.remove();
  return err;
}

static int bind_xwayland_file(XWaylandFile &file, int fd, bool reclaim)
{
  int err = file.check_owner();
  if (err) return err;
  if (!lstat(file.backing, &file.info))
  {
    if (!S_ISSOCK(file.info.st_mode) || file.info.st_uid != geteuid() ||
        (!file.matches(file.path) && !reclaim)) return -EADDRINUSE;
    file.remove();
  }
  err = bind_xwayland_socket(fd, file.backing, false);
  if (err) return err;
  if (lstat(file.backing, &file.info) < 0 || !S_ISSOCK(file.info.st_mode)) return -EIO;
  if (!link(file.backing, file.path)) return 0;
  err = -errno;
  file.remove();
  return err == -EEXIST ? -EADDRINUSE : err;
}

static pid_t wait_for_child(pid_t pid, int *status, int options)
{
  pid_t result;
  do result = waitpid(pid, status, options);
  while (result < 0 && errno == EINTR);
  return result;
}

static int watch_xwayland(pid_t child, const sigset_t *signals)
{
  const int sigfd = signalfd(-1, signals, SFD_CLOEXEC);
  pollfd fds[] = {{XW_READY_FD, 0, 0}, {sigfd, POLLIN, 0}};
  int exit_status = 1;
  while (sigfd >= 0)
  {
    const int result = poll(fds, 2, -1);
    if (result < 0 && errno == EINTR) continue;
    if (result < 0 || fds[0].revents || !(fds[1].revents & POLLIN)) break;
    signalfd_siginfo info;
    const ssize_t n = read(sigfd, &info, sizeof(info));
    if (n < 0 && errno == EINTR) continue;
    if (n != sizeof(info) || info.ssi_signo != SIGCHLD) break;
    if (child < 0) continue;
    int status;
    const pid_t result_pid = wait_for_child(child, &status, WNOHANG);
    if (result_pid < 0) return 1;
    if (result_pid == child)
    {
      exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
      char ready;
      if (recv(XW_READY_FD, &ready, 1, MSG_DONTWAIT) != 1) return exit_status;
      shutdown(XW_ABSTRACT_FD, SHUT_RDWR);
      shutdown(XW_FILE_FD, SHUT_RDWR);
      child = -1;
    }
  }
  if (child > 0)
  {
    kill(child, SIGKILL);
    wait_for_child(child, NULL, 0);
  }
  return exit_status;
}

static void xwayland_child_setup(gpointer data)
{
  XWaylandSocket *socket_path = (XWaylandSocket *)data;
  sigset_t signals, previous;
  sigemptyset(&signals);
  sigaddset(&signals, SIGTERM);
  sigaddset(&signals, SIGCHLD);
  if (sigprocmask(SIG_BLOCK, &signals, &previous) < 0 ||
      prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != socket_path->parent)
    _exit(1);

  XWaylandFile *file = &socket_path->file;
  int file_fd = XW_FILE_FD;
  int err = bind_xwayland_file(*file, file_fd, socket_path->reclaim);
  if ((err == -EACCES || err == -EROFS || err == -ENOENT) && *socket_path->fallback.path)
  {
    if (!lstat(file->path, &file->info)) err = -EADDRINUSE;
    else if (errno == ENOENT)
    {
      file = &socket_path->fallback;
      file_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      err = file_fd < 0 ? -errno : bind_xwayland_file(*file, file_fd, socket_path->reclaim);
    }
  }
  if (err)
  {
    if (err == -EADDRINUSE) send(XW_READY_FD, "busy\n", 5, MSG_NOSIGNAL);
    _exit(1);
  }
  const char prefix = file == &socket_path->file ? ':' : '/';
  pid_t child = -1;
  if (!listen(file_fd, SOMAXCONN) && send(XW_READY_FD, &prefix, 1, MSG_NOSIGNAL) == 1)
    child = fork();
  if (!child)
  {
    if (file_fd != XW_FILE_FD && dup2(file_fd, XW_FILE_FD) < 0) _exit(1);
    sigprocmask(SIG_SETMASK, &previous, NULL);
    return;
  }

  for (int fd = 0; fd < XW_READY_FD; ++fd) close(fd);
#ifdef SYS_close_range
  if (syscall(SYS_close_range, XW_LOCK_FD + 1, ~0U, 0) < 0)
#endif
    for (int fd = getdtablesize() - 1; fd > XW_LOCK_FD; --fd) close(fd);
  prctl(PR_SET_NAME, "xwayland-watch");

  const int status = child > 0 ? watch_xwayland(child, &signals) : 1;
  file->remove();
  socket_path->lock.remove();
  _exit(status);
}

static int wait_xwayland_ready(int fd, XWaylandSocket &socket_path)
{
  char buf[32];
  size_t pos = 0;
  const gint64 deadline = g_get_monotonic_time() + 10000000;
  while (pos < sizeof(buf))
  {
    const int remaining = (deadline - g_get_monotonic_time()) / 1000;
    if (remaining <= 0) return -ETIMEDOUT;
    pollfd pfd = {fd, POLLIN, 0};
    const int result = poll(&pfd, 1, remaining);
    if (result < 0 && errno == EINTR) continue;
    if (result <= 0) return result ? -errno : -ETIMEDOUT;
    const ssize_t n = read(fd, buf + pos, sizeof(buf) - pos);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return n ? -errno : -EPIPE;
    pos += n;
    if (buf[pos - 1] != '\n') continue;
    if (pos == 5 && !memcmp(buf, "busy\n", 5)) return -EADDRINUSE;
    if ((buf[0] == ':' || buf[0] == '/') && pos == strlen(socket_path.name) + 1 &&
        !memcmp(buf + 1, socket_path.name + 1, pos - 2))
    {
      if (buf[0] == ':') socket_path.fallback.path[0] = 0;
      return send(fd, "1", 1, MSG_NOSIGNAL) == 1 ? 0 : -EIO;
    }
    break;
  }
  return -EPROTO;
}

static void close_xwayland(int control, pid_t pid)
{
  shutdown(control, SHUT_RDWR);
  close(control);
  wait_for_child(pid, NULL, 0);
}

static int start_xwayland(int wm, int wayland, int listener, int lock_fd, const char *const *env,
    XWaylandSocket &socket_path, pid_t &pid)
{
  int ready[2];
  const int file_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (file_fd < 0) return -errno;
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ready) < 0)
  {
    const int err = -errno;
    close(file_fd);
    return err;
  }
  const char *args[] = {"Xwayland", socket_path.name, "-displayfd", G_STRINGIFY(XW_READY_FD), "-wm", "3",
      "-listenfd", G_STRINGIFY(XW_ABSTRACT_FD), "-listenfd", G_STRINGIFY(XW_FILE_FD), "-rootless",
      "-nolisten", "tcp", NULL};
  const int source_fds[] = {wm, wayland, ready[1], listener, file_fd, lock_fd};
  const int target_fds[] = {3, 4, XW_READY_FD, XW_ABSTRACT_FD, XW_FILE_FD, XW_LOCK_FD};
  const bool spawned = g_spawn_async_with_pipes_and_fds(NULL, args, env,
      (GSpawnFlags)(G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_SEARCH_PATH | G_SPAWN_CHILD_INHERITS_STDIN),
      xwayland_child_setup, &socket_path, -1, -1, -1, source_fds, target_fds, 6, &pid, NULL, NULL, NULL, NULL);
  close(file_fd);
  close(ready[1]);
  const int result = spawned ? wait_xwayland_ready(ready[0], socket_path) : -EIO;
  if (!result) socket_path.control = ready[0];
  else
  {
    if (spawned) close_xwayland(ready[0], pid);
    else close(ready[0]);
    pid = -1;
  }
  return result;
}

static pid_t launch_xwayland(int wm, int wayland, XWaylandSocket &socket_path)
{
  extern char **environ;
  WDL_TypedBuf<const char *> env;
  for (char **p = environ; *p; ++p)
    if (strncmp(*p, "WAYLAND_SOCKET=", 15) && strncmp(*p, "DISPLAY=", 8)) env.Add(*p);
  env.Add("WAYLAND_SOCKET=4");
  env.Add(NULL);
  const char *runtime = g_get_user_runtime_dir();
  pid_t pid = -1;
  for (int number = 65536; number < INT_MAX; ++number)
  {
    snprintf(socket_path.name, sizeof(socket_path.name), ":%d", number);
    socket_path.file.set("/tmp/.X11-unix", "X", number, "");
    socket_path.fallback.set(runtime, "swell-X", number, "");
    socket_path.lock.set("/tmp", ".X", number, "-lock");
    const int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0) break;
    int lock_fd = -1;
    int err = bind_xwayland_socket(listener, socket_path.file.path, true);
    if (!err && listen(listener, SOMAXCONN) < 0) err = -errno;
    if (!err && !(err = socket_path.file.check_owner()))
    {
      XWaylandFile &lock = socket_path.lock;
      err = lock_xwayland_display(lock, socket_path.parent, lock_fd, socket_path.reclaim);
      if ((err == -EACCES || err == -EROFS) && lock_fd < 0 && *socket_path.fallback.path &&
          lstat(lock.path, &lock.info) < 0 && errno == ENOENT)
      {
        lock.set(runtime, "swell-X", number, "-lock");
        err = lock_xwayland_display(lock, socket_path.parent, lock_fd, socket_path.reclaim);
      }
      if (!err)
      {
        err = start_xwayland(wm, wayland, listener, lock_fd, env.Get(), socket_path, pid);
        if (err) lock.remove();
      }
    }
    if (lock_fd >= 0) close(lock_fd);
    close(listener);
    if (err != -EADDRINUSE) break;
  }
  return pid;
}

static pid_t xw_spawn_xwayland(XWaylandSocket &socket_path, int *wm_fd)
{
  *wm_fd = -1;
  wl_display *display = wl_display_connect(NULL);
  if (!display) return -1;
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets))
  {
    wl_display_disconnect(display);
    return -1;
  }
  WaylandConnection *connection = new WaylandConnection(display, sockets[0]);
  const int server = wl_display_get_fd(display);
  const int flags = fcntl(server, F_GETFL);
  int wm[2];
  if (flags < 0 || fcntl(server, F_SETFL, flags & ~O_NONBLOCK) < 0 ||
      socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wm) < 0)
  {
    close(sockets[1]);
    connection->release();
    return -1;
  }

  connection->retain();
  GThread *to_server = g_thread_try_new("xwayland-send", relay_to_server, connection, NULL);
  if (!to_server) connection->release();
  connection->retain();
  GThread *to_client = g_thread_try_new("xwayland-recv", relay_from_server, connection, NULL);
  if (!to_client) connection->release();

  const pid_t pid = to_server && to_client ? launch_xwayland(wm[1], sockets[1], socket_path) : -1;
  close(wm[1]);
  close(sockets[1]);
  if (pid > 0)
  {
    *wm_fd = wm[0];
    g_thread_unref(to_server);
    g_thread_unref(to_client);
  }
  else
  {
    close(wm[0]);
    connection->stop();
    if (to_server) g_thread_join(to_server);
    if (to_client) g_thread_join(to_client);
  }
  connection->release();
  return pid;
}

struct WMAtoms : xcb_ewmh_connection_t
{
  xcb_atom_t WM_DELETE_WINDOW, WM_TAKE_FOCUS, WM_STATE, WM_S0;
  xcb_atom_t _REAPERX_TIMESTAMP, _REAPERX_POPUP_PIXMAP, _XEMBED_INFO;
  xcb_atom_t XdndSelection, XdndAware, XdndEnter, XdndPosition;
  xcb_atom_t XdndStatus, XdndDrop, XdndFinished, XdndLeave, XdndActionCopy;
  xcb_atom_t uri_list, dnd_data, targets, motif_hints;
};

#define WM_STATE_WITHDRAWN 0
#define WM_STATE_NORMAL 1
#define WM_STATE_ICONIC 3

struct WMWindowState
{
  bool input_hint;
  bool take_focus;
  bool can_close;
  bool focus_on_map;
};

class XWaylandWM
{
public:
  explicit XWaylandWM(xcb_connection_t *connection);
  xcb_connection_t *connection() const { return connection_; }
  xcb_window_t host_focus_window() const { return support_win_; }
  const WMAtoms &atoms() const { return atoms_; }
  bool owns_window(xcb_window_t window, xcb_window_t gui, bool include_child_processes = false);
  enum WindowType
  {
    NORMAL,
    POPUP,
    XEMBED_POPUP,
    DRAG_ICON
  };
  WindowType window_type(xcb_window_t window, bool override_redirect);
  bool window_decorated(xcb_window_t window);
  bool takes_focus_on_map(xcb_window_t window) const
  {
    const WMWindowState *state = states_.GetPtr(window);
    return state && state->focus_on_map;
  }
  bool can_close(xcb_window_t window) const
  {
    const WMWindowState *state = states_.GetPtr(window);
    return state && state->can_close;
  }
  int xembed_mapped(xcb_window_t window);

  static XWaylandWM *init_bridge_wm();
  static const char *display_name();

  void announce_wm(xcb_window_t support_win);

  bool handle_event(xcb_generic_event_t *ev);

  void track_window(xcb_window_t w);
  void untrack_window(xcb_window_t w);

  void set_active_window(xcb_window_t window);
  void send_take_focus(xcb_window_t w, xcb_timestamp_t t);

  void dnd_init();

  bool dnd_has_pending() const { return dnd_pending_; }

  bool dnd_take_pending_path(char *out, size_t outsz);

  void dnd_release_source_button(xcb_connection_t *connection);

  xcb_window_t dnd_catcher_window() const { return dnd_catcher_; }

  void drop_files(xcb_window_t target, POINT point, const WDL_FastString &uris, unsigned version);

  void (*on_unhandled_event)(xcb_generic_event_t *ev, xcb_window_t parent) = NULL;

private:
  void init_atoms();
  void set_wm_state(xcb_window_t w, int state);
  void read_wm_protocols(xcb_window_t w, WMWindowState &st);
  void read_wm_hints(xcb_window_t w, WMWindowState &st);

  bool on_map_request(xcb_map_request_event_t *ev);
  bool on_configure_request(xcb_configure_request_event_t *ev);
  bool handle_modal_position(const xcb_configure_request_event_t *ev);
  bool on_unmap_notify(xcb_unmap_notify_event_t *ev);
  bool on_destroy_notify(xcb_destroy_notify_event_t *ev);

  bool dnd_handle_event(xcb_generic_event_t *ev);
  void dnd_catcher_show(bool on);
  void dnd_send_status(xcb_window_t src, bool accept);
  void dnd_send_finished(xcb_window_t src, bool accepted);
  void dnd_reset_payload();
  bool drop_handle_event(xcb_generic_event_t *ev);
  void drop_finish();
  static gboolean drop_timeout(gpointer data);

  xcb_connection_t *connection_;
  xcb_window_t root_;
  WMAtoms atoms_ = {};
  xcb_window_t pending_focus_ = XCB_NONE;
  uint16_t focus_sequence_ = 0;
  WDL_KeyedArrayImpl<xcb_window_t, WMWindowState> states_;
  xcb_window_t support_win_ = XCB_NONE;
  xcb_window_t active_window_ = ~0U;

  xcb_window_t dnd_catcher_ = 0;
  int dnd_xfixes_evt_base_ = -1;
  xcb_window_t dnd_source_ = 0;
  bool dnd_requested_ = false;
  char dnd_uri_[8192] = {};
  bool dnd_have_uri_ = false;
  bool dnd_pending_ = false;
  xcb_window_t drop_source_ = XCB_NONE, drop_target_ = XCB_NONE;
  WDL_FastString drop_uris_;
  guint drop_timeout_ = 0;
  bool drop_sent_ = false;
};

XWaylandWM::XWaylandWM(xcb_connection_t *connection)
    : connection_(connection), root_(xcb_setup_roots_iterator(xcb_get_setup(connection)).data->root)
{
  init_atoms();
}

static char s_xwayland_display[sizeof(sockaddr_un::sun_path)];
static XWaylandWM *g_wm = NULL;
static XErrorHandler previous_x_error;

static int xlib_error(Display *display, XErrorEvent *event)
{
  if (!strcmp(DisplayString(display), s_xwayland_display)) return 0;
  return previous_x_error(display, event);
}

struct XEventSource
{
  GSource source;
  GPollFD poll;
  xcb_connection_t *connection;
  xcb_generic_event_t *event;
  xcb_window_t parent;
};

static gboolean xcb_event_prepare(GSource *source, gint *timeout)
{
  *timeout = -1;
  XEventSource *xcb_source = (XEventSource *)source;
  if (!xcb_source->event) xcb_source->event = xcb_poll_for_queued_event(xcb_source->connection);
  return xcb_source->event != NULL;
}

static gboolean xcb_event_check(GSource *source)
{
  XEventSource *xcb_source = (XEventSource *)source;
  if (!xcb_source->event) xcb_source->event = xcb_poll_for_event(xcb_source->connection);
  return xcb_source->event || (xcb_source->poll.revents & (G_IO_HUP | G_IO_ERR));
}

static void xwayland_disconnected();

static gboolean xcb_event_dispatch(GSource *source, GSourceFunc, gpointer)
{
  XEventSource *xcb_source = (XEventSource *)source;
  const gint64 deadline = g_get_monotonic_time() + 2000;
  for (int n = 0; n < 64 && g_wm; ++n)
  {
    xcb_generic_event_t *ev = xcb_source->event;
    xcb_source->event = NULL;
    if (!ev) ev = xcb_poll_for_event(xcb_source->connection);
    if (!ev) break;
    g_wm->handle_event(ev);
    if (g_wm->on_unhandled_event) g_wm->on_unhandled_event(ev, xcb_source->parent);
    free(ev);
    if (g_source_is_destroyed(source)) return G_SOURCE_REMOVE;
    if (g_get_monotonic_time() >= deadline) break;
  }
  if (!g_wm) return G_SOURCE_REMOVE;
  if (xcb_connection_has_error(xcb_source->connection))
  {
    if (xcb_source->connection == g_wm->connection()) xwayland_disconnected();
    return G_SOURCE_REMOVE;
  }
  xcb_flush(xcb_source->connection);
  return G_SOURCE_CONTINUE;
}

static void xcb_event_finalize(GSource *source)
{
  free(((XEventSource *)source)->event);
}

static GSource *watch_xcb_connection(xcb_connection_t *connection, xcb_window_t parent = XCB_NONE)
{
  static GSourceFuncs funcs = {
      xcb_event_prepare, xcb_event_check, xcb_event_dispatch, xcb_event_finalize, NULL, NULL};
  GSource *source = g_source_new(&funcs, sizeof(XEventSource));
  XEventSource *xcb_source = (XEventSource *)source;
  xcb_source->connection = connection;
  xcb_source->parent = parent;
  xcb_source->poll.fd = xcb_get_file_descriptor(connection);
  xcb_source->poll.events = G_IO_IN | G_IO_HUP | G_IO_ERR;
  g_source_add_poll(source, &xcb_source->poll);
  g_source_attach(source, NULL);
  return source;
}

const char *XWaylandWM::display_name()
{
  return s_xwayland_display;
}

static gboolean xwayland_exited(gint control, GIOCondition, gpointer data)
{
  close_xwayland(control, GPOINTER_TO_INT(data));
  return G_SOURCE_REMOVE;
}

XWaylandWM *XWaylandWM::init_bridge_wm()
{
  if (g_wm) return g_wm;

  int wm_fd;
  XWaylandSocket socket_path = {getpid()};
  const pid_t pid = xw_spawn_xwayland(socket_path, &wm_fd);
  if (pid < 0) return NULL;

  xcb_connection_t *connection = xcb_connect_to_fd(wm_fd, NULL);
  if (xcb_connection_has_error(connection))
  {
    xcb_disconnect(connection);
    close_xwayland(socket_path.control, pid);
    return NULL;
  }

  g_unix_fd_add(socket_path.control, (GIOCondition)(G_IO_HUP | G_IO_ERR),
      xwayland_exited, GINT_TO_POINTER(pid));
  free(xcb_composite_query_version_reply(connection, xcb_composite_query_version(connection, 0, 4), NULL));
  g_wm = new XWaylandWM(connection);

  xcb_window_t support = xcb_generate_id(connection);
  xcb_create_window(connection, XCB_COPY_FROM_PARENT, support, g_wm->root_, -2, -2, 1, 1, 0,
      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL);
  xcb_map_window(connection, support);
  g_wm->announce_wm(support);

  const char *name = socket_path.name;
  if (socket_path.fallback.path[0])
  {
    char local[64];
    snprintf(local, sizeof(local), "unix/%s", name);
    xcb_connection_t *probe = xcb_connect(local, NULL);
    if (xcb_connection_has_error(probe)) name = socket_path.fallback.path;
    xcb_disconnect(probe);
  }
  lstrcpyn_safe(s_xwayland_display, name, sizeof(s_xwayland_display));
  previous_x_error = XSetErrorHandler(xlib_error);
  setenv("DISPLAY", name, 1);

  const xcb_font_t font = xcb_generate_id(connection);
  const xcb_cursor_t cursor = xcb_generate_id(connection);
  xcb_open_font(connection, font, 6, "cursor");
  xcb_create_glyph_cursor(connection, cursor, font, font, XC_left_ptr, XC_left_ptr + 1,
      0, 0, 0, 65535, 65535, 65535);
  xcb_change_window_attributes(connection, g_wm->root_, XCB_CW_CURSOR, &cursor);
  xcb_free_cursor(connection, cursor);
  xcb_close_font(connection, font);

  g_source_unref(watch_xcb_connection(connection));

  DEBUG_PRINT("[WM] initialised\n");
  return g_wm;
}

void XWaylandWM::init_atoms()
{
  xcb_intern_atom_cookie_t *cookies = xcb_ewmh_init_atoms(connection_, &atoms_);
  struct
  {
    const char *name;
    xcb_atom_t *atom;
  } extra[] = {{"WM_DELETE_WINDOW", &atoms_.WM_DELETE_WINDOW}, {"WM_TAKE_FOCUS", &atoms_.WM_TAKE_FOCUS},
      {"WM_STATE", &atoms_.WM_STATE}, {"WM_S0", &atoms_.WM_S0},
      {"_REAPERX_POPUP_PIXMAP", &atoms_._REAPERX_POPUP_PIXMAP},
      {"_REAPERX_TIMESTAMP", &atoms_._REAPERX_TIMESTAMP}, {"_XEMBED_INFO", &atoms_._XEMBED_INFO},
      {"XdndSelection", &atoms_.XdndSelection}, {"XdndAware", &atoms_.XdndAware},
      {"XdndEnter", &atoms_.XdndEnter}, {"XdndPosition", &atoms_.XdndPosition},
      {"XdndStatus", &atoms_.XdndStatus}, {"XdndDrop", &atoms_.XdndDrop},
      {"XdndFinished", &atoms_.XdndFinished}, {"XdndLeave", &atoms_.XdndLeave},
      {"XdndActionCopy", &atoms_.XdndActionCopy}, {"text/uri-list", &atoms_.uri_list},
      {"XWB_DND_DATA", &atoms_.dnd_data}, {"TARGETS", &atoms_.targets},
      {"_MOTIF_WM_HINTS", &atoms_.motif_hints}};
  xcb_intern_atom_cookie_t requests[sizeof(extra) / sizeof(extra[0])];
  for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); ++i)
    requests[i] = xcb_intern_atom(connection_, false, strlen(extra[i].name), extra[i].name);
  xcb_ewmh_init_atoms_replies(&atoms_, cookies, NULL);
  for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); ++i)
  {
    xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(connection_, requests[i], NULL);
    if (reply) *extra[i].atom = reply->atom;
    free(reply);
  }
}

void XWaylandWM::announce_wm(xcb_window_t support_win)
{
  support_win_ = support_win;
  set_active_window(XCB_NONE);
  xcb_ewmh_set_supporting_wm_check(&atoms_, root_, support_win);
  xcb_ewmh_set_supporting_wm_check(&atoms_, support_win, support_win);
  const char *name = "REAPERXBridge";
  xcb_ewmh_set_wm_name(&atoms_, support_win, strlen(name), name);
  xcb_atom_t supported[] = {atoms_._NET_WM_STATE, atoms_._NET_WM_STATE_MODAL, atoms_._NET_WM_STATE_ABOVE,
      atoms_._NET_ACTIVE_WINDOW, atoms_._NET_WM_WINDOW_TYPE, atoms_._NET_WM_WINDOW_TYPE_DIALOG,
      atoms_._NET_WM_WINDOW_TYPE_POPUP_MENU, atoms_._NET_WM_WINDOW_TYPE_NORMAL,
      atoms_._NET_SUPPORTING_WM_CHECK, atoms_._NET_WM_NAME, atoms_._NET_WM_USER_TIME};
  xcb_ewmh_set_supported(&atoms_, 0, sizeof(supported) / sizeof(supported[0]), supported);
  const uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
                        XCB_EVENT_MASK_PROPERTY_CHANGE;
  xcb_change_window_attributes(connection_, root_, XCB_CW_EVENT_MASK, &mask);
  const uint32_t support_mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
  xcb_change_window_attributes(connection_, support_win, XCB_CW_EVENT_MASK, &support_mask);
  xcb_composite_redirect_subwindows(connection_, root_, XCB_COMPOSITE_REDIRECT_MANUAL);
  xcb_set_selection_owner(connection_, support_win, atoms_.WM_S0, XCB_CURRENT_TIME);
  xcb_flush(connection_);
}

void XWaylandWM::set_active_window(xcb_window_t window)
{
  if (active_window_ == window) return;
  active_window_ = window;
  xcb_ewmh_set_active_window(&atoms_, 0, window);
  xcb_flush(connection_);
}

void XWaylandWM::track_window(xcb_window_t w)
{
  if (states_.Exists(w)) return;

  WMWindowState st{};
  st.input_hint = true;

  xcb_get_window_attributes_cookie_t attributes_request = xcb_get_window_attributes(connection_, w);
  read_wm_protocols(w, st);
  read_wm_hints(w, st);

  uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
  xcb_get_window_attributes_reply_t *attributes =
      xcb_get_window_attributes_reply(connection_, attributes_request, NULL);
  if (attributes)
  {
    mask |= attributes->your_event_mask;
    free(attributes);
  }
  xcb_change_window_attributes(connection_, w, XCB_CW_EVENT_MASK, &mask);

  states_.Insert(w, st);
}

void XWaylandWM::untrack_window(xcb_window_t w)
{
  states_.Delete(w);
  if (pending_focus_ == w) pending_focus_ = XCB_NONE;
}

bool XWaylandWM::handle_event(xcb_generic_event_t *ev)
{
  if (drop_handle_event(ev)) return true;
  if (dnd_handle_event(ev)) return true;
  switch (ev->response_type & 0x7f)
  {
    case XCB_MAP_REQUEST:
      return on_map_request((xcb_map_request_event_t *)ev);
    case XCB_CONFIGURE_REQUEST:
      return on_configure_request((xcb_configure_request_event_t *)ev);
    case XCB_UNMAP_NOTIFY:
      return on_unmap_notify((xcb_unmap_notify_event_t *)ev);
    case XCB_DESTROY_NOTIFY:
      return on_destroy_notify((xcb_destroy_notify_event_t *)ev);
    case XCB_PROPERTY_NOTIFY:
    {
      xcb_property_notify_event_t *property = (xcb_property_notify_event_t *)ev;
      if (property->window == support_win_ && property->atom == atoms_._REAPERX_TIMESTAMP)
      {
        if (property->sequence != focus_sequence_) return true;
        WMWindowState *state = states_.GetPtr(pending_focus_);
        if (state != NULL)
        {
          if (state->input_hint)
            xcb_set_input_focus(connection_, XCB_INPUT_FOCUS_PARENT, pending_focus_, property->time);
          if (state->take_focus) send_take_focus(pending_focus_, property->time);
        }
        pending_focus_ = XCB_NONE;
        return true;
      }
      WMWindowState *state = states_.GetPtr(property->window);
      if (state != NULL)
      {
        if (property->atom == atoms_.WM_PROTOCOLS) read_wm_protocols(property->window, *state);
        if (property->atom == XCB_ATOM_WM_HINTS) read_wm_hints(property->window, *state);
      }
      break;
    }
  }
  return false;
}

bool XWaylandWM::on_map_request(xcb_map_request_event_t *ev)
{
  const auto time_request = xcb_ewmh_get_wm_user_time(&atoms_, ev->window);
  track_window(ev->window);
  xcb_map_window(connection_, ev->window);
  set_wm_state(ev->window, WM_STATE_NORMAL);
  uint32_t user_time;
  const bool activate = !xcb_ewmh_get_cardinal_reply(&atoms_, time_request, &user_time, NULL) || user_time;
  WMWindowState *state = states_.GetPtr(ev->window);
  if (state)
  {
    state->focus_on_map = activate && (state->input_hint || state->take_focus);
    if (!state->focus_on_map) return true;
    pending_focus_ = ev->window;
    focus_sequence_ = xcb_change_property(connection_, XCB_PROP_MODE_APPEND, support_win_,
        atoms_._REAPERX_TIMESTAMP, XCB_ATOM_ATOM, 32, 0, NULL)
                          .sequence;
  }
  return true;
}

bool XWaylandWM::on_configure_request(xcb_configure_request_event_t *ev)
{
  xcb_configure_window_value_list_t values = {};
  values.x = ev->x;
  values.y = ev->y;
  values.width = ev->width;
  values.height = ev->height;
  values.border_width = ev->border_width;
  values.sibling = ev->sibling;
  values.stack_mode = ev->stack_mode;
  uint16_t mask = ev->value_mask;
  const uint16_t position = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y;
  if (handle_modal_position(ev)) mask &= ~position;
  else if (!(mask & position))
  {
    xcb_size_hints_t hints = {};
    if (xcb_icccm_get_wm_normal_hints_reply(
            connection_, xcb_icccm_get_wm_normal_hints(connection_, ev->window), &hints, NULL) &&
        (hints.flags & (XCB_ICCCM_SIZE_HINT_P_POSITION | XCB_ICCCM_SIZE_HINT_US_POSITION)))
    {
      values.x = hints.x;
      values.y = hints.y;
      mask |= position;
    }
  }
  if (mask) xcb_configure_window_aux(connection_, ev->window, mask, &values);
  xcb_get_geometry_reply_t *geometry =
      xcb_get_geometry_reply(connection_, xcb_get_geometry(connection_, ev->window), NULL);
  if (geometry)
  {
    xcb_configure_notify_event_t event = {};
    event.response_type = XCB_CONFIGURE_NOTIFY;
    event.event = event.window = ev->window;
    event.x = geometry->x;
    event.y = geometry->y;
    event.width = geometry->width;
    event.height = geometry->height;
    event.border_width = geometry->border_width;
    xcb_send_event(connection_, false, ev->window, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char *)&event);
    free(geometry);
  }
  xcb_flush(connection_);
  return true;
}

bool XWaylandWM::on_unmap_notify(xcb_unmap_notify_event_t *ev)
{
  WMWindowState *state = states_.GetPtr(ev->window);
  if (!state) return false;

  set_wm_state(ev->window, WM_STATE_WITHDRAWN);
  if (pending_focus_ == ev->window) pending_focus_ = XCB_NONE;

  return false;
}

bool XWaylandWM::on_destroy_notify(xcb_destroy_notify_event_t *ev)
{
  untrack_window(ev->window);
  return false;
}

void XWaylandWM::send_take_focus(xcb_window_t w, xcb_timestamp_t t)
{
  xcb_client_message_event_t event = {};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.window = w;
  event.type = atoms_.WM_PROTOCOLS;
  event.format = 32;
  event.data.data32[0] = atoms_.WM_TAKE_FOCUS;
  event.data.data32[1] = t;
  xcb_send_event(connection_, false, w, XCB_EVENT_MASK_NO_EVENT, (const char *)&event);
}

void XWaylandWM::set_wm_state(xcb_window_t w, int state)
{
  const uint32_t data[] = {(uint32_t)state, XCB_NONE};
  xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, w, atoms_.WM_STATE, atoms_.WM_STATE, 32, 2, data);
}

void XWaylandWM::read_wm_protocols(xcb_window_t w, WMWindowState &st)
{
  st.take_focus = st.can_close = false;
  xcb_icccm_get_wm_protocols_reply_t protocols;
  if (!xcb_icccm_get_wm_protocols_reply(
          connection_, xcb_icccm_get_wm_protocols(connection_, w, atoms_.WM_PROTOCOLS), &protocols, NULL))
    return;
  for (uint32_t i = 0; i < protocols.atoms_len; ++i)
    if (protocols.atoms[i] == atoms_.WM_TAKE_FOCUS) st.take_focus = true;
    else if (protocols.atoms[i] == atoms_.WM_DELETE_WINDOW) st.can_close = true;
  xcb_icccm_get_wm_protocols_reply_wipe(&protocols);
}

void XWaylandWM::read_wm_hints(xcb_window_t w, WMWindowState &st)
{
  xcb_icccm_wm_hints_t hints;
  st.input_hint = true;
  if (xcb_icccm_get_wm_hints_reply(connection_, xcb_icccm_get_wm_hints(connection_, w), &hints, NULL) &&
      (hints.flags & XCB_ICCCM_WM_HINT_INPUT))
    st.input_hint = hints.input;
}

static uint32_t client_pid(xcb_connection_t *connection, xcb_window_t window)
{
  const xcb_res_client_id_spec_t spec = {window, XCB_RES_CLIENT_ID_MASK_LOCAL_CLIENT_PID};
  xcb_res_query_client_ids_reply_t *reply =
      xcb_res_query_client_ids_reply(connection, xcb_res_query_client_ids(connection, 1, &spec), NULL);
  if (!reply) return 0;
  uint32_t pid = 0;
  for (xcb_res_client_id_value_iterator_t it = xcb_res_query_client_ids_ids_iterator(reply); it.rem;
       xcb_res_client_id_value_next(&it))
  {
    if ((it.data->spec.mask & XCB_RES_CLIENT_ID_MASK_LOCAL_CLIENT_PID) &&
        xcb_res_client_id_value_value_length(it.data))
    {
      pid = *xcb_res_client_id_value_value(it.data);
      break;
    }
  }
  free(reply);
  return pid;
}

bool XWaylandWM::owns_window(xcb_window_t window, xcb_window_t gui, bool include_child_processes)
{
  if (!window || !gui) return false;
  uint32_t window_pid = 0, gui_pid = 0;
  xcb_get_property_cookie_t a = xcb_ewmh_get_wm_pid(&atoms_, window);
  xcb_get_property_cookie_t b = xcb_ewmh_get_wm_pid(&atoms_, gui);
  xcb_ewmh_get_cardinal_reply(&atoms_, a, &window_pid, NULL);
  xcb_ewmh_get_cardinal_reply(&atoms_, b, &gui_pid, NULL);
  const uint32_t client_mask = ~xcb_get_setup(connection_)->resource_id_mask;
  if ((!window_pid || !gui_pid) && (window & client_mask) == (gui & client_mask)) return true;
  if (!window_pid) window_pid = client_pid(connection_, window);
  if (!gui_pid) gui_pid = client_pid(connection_, gui);
  if (window_pid && window_pid == gui_pid) return true;
  if (!include_child_processes) return false;
  for (int depth = 0; window_pid > 1 && gui_pid > 1 && depth < 64; ++depth)
  {
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/%u/stat", window_pid);
    FILE *fp = fopen(path, "r");
    if (!fp) break;
    const size_t len = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[len] = 0;
    const char *p = strrchr(buf, ')');
    if (!p || sscanf(p + 1, " %*c %u", &window_pid) != 1) break;
    if (window_pid == gui_pid) return true;
  }
  return false;
}

int XWaylandWM::xembed_mapped(xcb_window_t window)
{
  const xcb_atom_t atom = atoms_._XEMBED_INFO;
  xcb_get_property_reply_t *reply = xcb_get_property_reply(
      connection_, xcb_get_property(connection_, false, window, atom, atom, 0, 2), NULL);
  int mapped = -1;
  if (reply && reply->type == atom && reply->format == 32 && reply->value_len >= 2)
    mapped = ((const uint32_t *)xcb_get_property_value(reply))[1] & 1;
  free(reply);
  return mapped;
}

XWaylandWM::WindowType XWaylandWM::window_type(xcb_window_t window, bool override_redirect)
{
  xcb_ewmh_get_atoms_reply_t types;
  xcb_atom_t type = XCB_NONE;
  if (xcb_ewmh_get_wm_window_type_reply(
          &atoms_, xcb_ewmh_get_wm_window_type(&atoms_, window), &types, NULL))
  {
    for (uint32_t i = 0; i < types.atoms_len; ++i)
    {
      const xcb_atom_t candidate = types.atoms[i];
      if (candidate == atoms_._NET_WM_WINDOW_TYPE_DND)
      {
        type = candidate;
        break;
      }
      if ((!type || type == atoms_._NET_WM_WINDOW_TYPE_NORMAL) &&
          (candidate == atoms_._NET_WM_WINDOW_TYPE_NORMAL || candidate == atoms_._NET_WM_WINDOW_TYPE_DIALOG ||
              candidate == atoms_._NET_WM_WINDOW_TYPE_UTILITY ||
              candidate == atoms_._NET_WM_WINDOW_TYPE_POPUP_MENU ||
              candidate == atoms_._NET_WM_WINDOW_TYPE_MENU ||
              candidate == atoms_._NET_WM_WINDOW_TYPE_DROPDOWN_MENU ||
              candidate == atoms_._NET_WM_WINDOW_TYPE_COMBO || candidate == atoms_._NET_WM_WINDOW_TYPE_TOOLTIP))
        type = candidate;
    }
    xcb_ewmh_get_atoms_reply_wipe(&types);
  }
  if (type == atoms_._NET_WM_WINDOW_TYPE_DND) return DRAG_ICON;
  if (type == atoms_._NET_WM_WINDOW_TYPE_POPUP_MENU || type == atoms_._NET_WM_WINDOW_TYPE_MENU ||
      type == atoms_._NET_WM_WINDOW_TYPE_DROPDOWN_MENU || type == atoms_._NET_WM_WINDOW_TYPE_TOOLTIP)
    return POPUP;
  if (override_redirect) return xembed_mapped(window) == 1 ? XEMBED_POPUP : POPUP;
  if (type == atoms_._NET_WM_WINDOW_TYPE_COMBO) return POPUP;
  if (type && (type != atoms_._NET_WM_WINDOW_TYPE_NORMAL ||
               (can_close(window) && takes_focus_on_map(window))))
    return NORMAL;
  return window_decorated(window) ? NORMAL : POPUP;
}

bool XWaylandWM::window_decorated(xcb_window_t window)
{
  xcb_get_property_reply_t *motif = xcb_get_property_reply(connection_,
      xcb_get_property(connection_, false, window, atoms_.motif_hints, atoms_.motif_hints, 0, 5), NULL);
  bool undecorated = false;
  if (motif && motif->format == 32 && motif->value_len >= 3)
  {
    const uint32_t *values = (const uint32_t *)xcb_get_property_value(motif);
    undecorated = (values[0] & (1U << 1)) && !values[2];
  }
  free(motif);
  return !undecorated;
}

void XWaylandWM::dnd_init()
{
  if (dnd_catcher_) return;
  const xcb_query_extension_reply_t *extension = xcb_get_extension_data(connection_, &xcb_xfixes_id);
  if (!extension || !extension->present) return;
  xcb_xfixes_query_version_reply_t *version =
      xcb_xfixes_query_version_reply(connection_, xcb_xfixes_query_version(connection_, 5, 0), NULL);
  if (!version) return;
  free(version);
  dnd_xfixes_evt_base_ = extension->first_event;
  xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(connection_)).data;
  dnd_catcher_ = xcb_generate_id(connection_);
  const uint32_t override_redirect = true;
  xcb_create_window(connection_, XCB_COPY_FROM_PARENT, dnd_catcher_, root_, 0, 0, screen->width_in_pixels,
      screen->height_in_pixels, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
      XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
  const uint32_t ver = 5;
  xcb_change_property(
      connection_, XCB_PROP_MODE_REPLACE, dnd_catcher_, atoms_.XdndAware, XCB_ATOM_ATOM, 32, 1, &ver);
  xcb_xfixes_select_selection_input(connection_, root_, atoms_.XdndSelection,
      XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
          XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
          XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
  xcb_flush(connection_);
}

void XWaylandWM::dnd_catcher_show(bool on)
{
  if (!dnd_catcher_) return;
  if (on)
  {
    const uint32_t above = XCB_STACK_MODE_ABOVE;
    xcb_configure_window(connection_, dnd_catcher_, XCB_CONFIG_WINDOW_STACK_MODE, &above);
    xcb_map_window(connection_, dnd_catcher_);
  }
  else
  {
    xcb_unmap_window(connection_, dnd_catcher_);
    dnd_source_ = XCB_NONE;
  }
  xcb_flush(connection_);
}

void XWaylandWM::dnd_send_status(xcb_window_t src, bool accepted)
{
  xcb_client_message_event_t event = {};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.window = src;
  event.type = atoms_.XdndStatus;
  event.format = 32;
  event.data.data32[0] = dnd_catcher_;
  event.data.data32[1] = accepted ? 1 : 0;
  event.data.data32[4] = accepted ? atoms_.XdndActionCopy : XCB_NONE;
  xcb_send_event(connection_, false, src, XCB_EVENT_MASK_NO_EVENT, (const char *)&event);
  xcb_flush(connection_);
}

void XWaylandWM::dnd_send_finished(xcb_window_t src, bool accepted)
{
  xcb_client_message_event_t event = {};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.window = src;
  event.type = atoms_.XdndFinished;
  event.format = 32;
  event.data.data32[0] = dnd_catcher_;
  event.data.data32[1] = accepted ? 1 : 0;
  event.data.data32[2] = accepted ? atoms_.XdndActionCopy : XCB_NONE;
  xcb_send_event(connection_, false, src, XCB_EVENT_MASK_NO_EVENT, (const char *)&event);
  xcb_flush(connection_);
}

void XWaylandWM::dnd_reset_payload()
{
  dnd_requested_ = false;
  dnd_have_uri_ = false;
  dnd_pending_ = false;
  dnd_uri_[0] = 0;
}

bool XWaylandWM::dnd_handle_event(xcb_generic_event_t *ev)
{
  if (!dnd_catcher_ || !connection_) return false;

  if (dnd_xfixes_evt_base_ >= 0 &&
      (ev->response_type & 0x7f) == dnd_xfixes_evt_base_ + XCB_XFIXES_SELECTION_NOTIFY)
  {
    xcb_xfixes_selection_notify_event_t *se = (xcb_xfixes_selection_notify_event_t *)ev;
    if (se->selection == atoms_.XdndSelection)
    {
      dnd_reset_payload();
      dnd_catcher_show(se->owner != XCB_NONE && se->owner != drop_source_);
    }
    return true;
  }

  if ((ev->response_type & 0x7f) == XCB_CLIENT_MESSAGE &&
      ((xcb_client_message_event_t *)ev)->window == dnd_catcher_)
  {
    const xcb_atom_t mt = ((xcb_client_message_event_t *)ev)->type;
    const xcb_window_t src = (xcb_window_t)((xcb_client_message_event_t *)ev)->data.data32[0];

    if (mt == atoms_.XdndEnter)
    {
      dnd_source_ = src;
      return true;
    }
    if (mt == atoms_.XdndPosition)
    {
      dnd_send_status(src, true);

      if (!dnd_requested_)
      {
        dnd_requested_ = true;
        dnd_source_ = src;
        xcb_convert_selection(connection_, dnd_catcher_, atoms_.XdndSelection, atoms_.uri_list,
            atoms_.dnd_data, XCB_CURRENT_TIME);
        xcb_flush(connection_);
      }
      return true;
    }
    if (mt == atoms_.XdndLeave)
    {
      dnd_catcher_show(false);
      dnd_reset_payload();
      return true;
    }
    if (mt == atoms_.XdndDrop)
    {
      dnd_send_finished(src, dnd_have_uri_ && !dnd_pending_);
      dnd_catcher_show(false);
      dnd_reset_payload();
      return true;
    }
    return true;
  }

  if ((ev->response_type & 0x7f) == XCB_SELECTION_NOTIFY &&
      ((xcb_selection_notify_event_t *)ev)->requestor == dnd_catcher_)
  {
    if (!dnd_source_ || !dnd_requested_) return true;
    if (((xcb_selection_notify_event_t *)ev)->property != XCB_NONE)
    {
      xcb_get_property_reply_t *reply = xcb_get_property_reply(connection_,
          xcb_get_property(
              connection_, true, dnd_catcher_, atoms_.dnd_data, atoms_.uri_list, 0, sizeof(dnd_uri_) / 4),
          NULL);
      if (reply && reply->format == 8 && !reply->bytes_after)
      {
        size_t len = xcb_get_property_value_length(reply);
        if (len < sizeof(dnd_uri_))
        {
          memcpy(dnd_uri_, xcb_get_property_value(reply), len);
          dnd_uri_[len] = 0;
          dnd_have_uri_ = dnd_pending_ = true;
        }
      }
      free(reply);
    }
    return true;
  }

  return false;
}

bool XWaylandWM::dnd_take_pending_path(char *out, size_t outsz)
{
  if (out && outsz) out[0] = 0;
  if (!dnd_pending_) return false;
  dnd_pending_ = false;
  if (!out || !outsz) return false;
  swell_wayland_first_uri_path(dnd_uri_, strlen(dnd_uri_), out, outsz);
  dnd_have_uri_ = out[0] != 0;
  return dnd_have_uri_;
}

void XWaylandWM::dnd_release_source_button(xcb_connection_t *connection)
{
  if (!connection) return;
  xcb_query_pointer_reply_t *pointer =
      xcb_query_pointer_reply(connection, xcb_query_pointer(connection, root_), NULL);
  if (pointer)
  {
    xcb_test_fake_input(
        connection, XCB_MOTION_NOTIFY, 0, XCB_CURRENT_TIME, root_, pointer->root_x, pointer->root_y, 0);
    free(pointer);
  }
  xcb_test_fake_input(connection, XCB_BUTTON_RELEASE, 1, XCB_CURRENT_TIME, root_, 0, 0, 0);
  free(xcb_get_input_focus_reply(connection, xcb_get_input_focus(connection), NULL));
}

void XWaylandWM::drop_finish()
{
  if (drop_source_)
  {
    if (!drop_sent_ && drop_target_)
    {
      xcb_client_message_event_t event = {};
      event.response_type = XCB_CLIENT_MESSAGE;
      event.format = 32;
      event.window = drop_target_;
      event.type = atoms_.XdndLeave;
      event.data.data32[0] = drop_source_;
      xcb_send_event(connection_, false, drop_target_, 0, (const char *)&event);
    }
    xcb_destroy_window(connection_, drop_source_);
    xcb_flush(connection_);
  }
  if (drop_timeout_) g_source_remove(drop_timeout_);
  drop_timeout_ = 0;
  drop_source_ = drop_target_ = XCB_NONE;
  drop_uris_.Set("");
  drop_sent_ = false;
}

gboolean XWaylandWM::drop_timeout(gpointer data)
{
  XWaylandWM *wm = (XWaylandWM *)data;
  wm->drop_timeout_ = 0;
  wm->drop_finish();
  return G_SOURCE_REMOVE;
}

void XWaylandWM::drop_files(xcb_window_t target, POINT point, const WDL_FastString &uris, unsigned version)
{
  drop_finish();
  if (!target || !uris.GetLength() || (uint64_t)uris.GetLength() > xcb_get_maximum_request_length(connection_) * 4ULL - 24)
    return;
  drop_source_ = xcb_generate_id(connection_);
  drop_target_ = target;
  drop_uris_ = uris;
  xcb_create_window(connection_, XCB_COPY_FROM_PARENT, drop_source_, root_, 0, 0, 1, 1, 0,
      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, NULL);
  const uint32_t supported = 5;
  xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, drop_source_, atoms_.XdndAware,
      XCB_ATOM_ATOM, 32, 1, &supported);
  xcb_set_selection_owner(connection_, drop_source_, atoms_.XdndSelection, XCB_CURRENT_TIME);
  xcb_client_message_event_t event = {};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.format = 32;
  event.window = target;
  event.type = atoms_.XdndEnter;
  event.data.data32[0] = drop_source_;
  event.data.data32[1] = min(version, supported) << 24;
  event.data.data32[2] = atoms_.uri_list;
  xcb_send_event(connection_, false, target, 0, (const char *)&event);
  event.type = atoms_.XdndPosition;
  event.data.data32[1] = 0;
  event.data.data32[2] = ((uint32_t)point.x << 16) | (point.y & 0xffff);
  event.data.data32[3] = XCB_CURRENT_TIME;
  event.data.data32[4] = atoms_.XdndActionCopy;
  xcb_send_event(connection_, false, target, 0, (const char *)&event);
  xcb_flush(connection_);
  drop_timeout_ = g_timeout_add_seconds(10, drop_timeout, this);
}

bool XWaylandWM::drop_handle_event(xcb_generic_event_t *ev)
{
  if (!drop_source_) return false;
  const uint8_t type = ev->response_type & 0x7f;
  if (type == XCB_SELECTION_REQUEST)
  {
    const auto *request = (xcb_selection_request_event_t *)ev;
    if (request->owner != drop_source_ || request->selection != atoms_.XdndSelection) return false;
    xcb_selection_notify_event_t reply = {};
    reply.response_type = XCB_SELECTION_NOTIFY;
    reply.requestor = request->requestor;
    reply.selection = request->selection;
    reply.target = request->target;
    reply.time = request->time;
    const xcb_atom_t property = request->property ? request->property : request->target;
    if (request->target == atoms_.uri_list)
    {
      xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, request->requestor, property,
          atoms_.uri_list, 8, drop_uris_.GetLength(), drop_uris_.Get());
      reply.property = property;
    }
    else if (request->target == atoms_.targets)
    {
      const xcb_atom_t targets[] = {atoms_.targets, atoms_.uri_list};
      xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, request->requestor, property,
          XCB_ATOM_ATOM, 32, 2, targets);
      reply.property = property;
    }
    xcb_send_event(connection_, false, request->requestor, 0, (const char *)&reply);
    return true;
  }
  if (type == XCB_SELECTION_CLEAR && ((xcb_selection_clear_event_t *)ev)->owner == drop_source_)
  {
    drop_finish();
    return true;
  }
  if (type == XCB_DESTROY_NOTIFY && ((xcb_destroy_notify_event_t *)ev)->window == drop_target_)
  {
    drop_target_ = XCB_NONE;
    drop_finish();
    return false;
  }
  if (type != XCB_CLIENT_MESSAGE) return false;
  const auto *event = (xcb_client_message_event_t *)ev;
  if (event->window != drop_source_ || event->data.data32[0] != drop_target_) return false;
  if (event->type == atoms_.XdndStatus && !drop_sent_)
  {
    if (!(event->data.data32[1] & 1))
      drop_finish();
    else
    {
      xcb_client_message_event_t reply = {};
      reply.response_type = XCB_CLIENT_MESSAGE;
      reply.format = 32;
      reply.window = drop_target_;
      reply.type = atoms_.XdndDrop;
      reply.data.data32[0] = drop_source_;
      reply.data.data32[2] = XCB_CURRENT_TIME;
      xcb_send_event(connection_, false, drop_target_, 0, (const char *)&reply);
      drop_sent_ = true;
    }
    return true;
  }
  if (event->type == atoms_.XdndFinished)
  {
    drop_finish();
    return true;
  }
  return false;
}

class CapturePixmap
{
public:
  xcb_connection_t *connection = NULL;
  xcb_screen_t *screen = NULL;
  xcb_pixmap_t pixmap = 0;
  int width = 0, height = 0;
  xcb_render_pictforminfo_t format = {};
  cairo_format_t image_format = CAIRO_FORMAT_INVALID;

  CapturePixmap() = default;
  CapturePixmap(const CapturePixmap &) = delete;
  CapturePixmap &operator=(const CapturePixmap &) = delete;
  ~CapturePixmap() { reset(); }
  void reset();
  bool update(xcb_connection_t *conn, xcb_window_t window, xcb_pixmap_t next = XCB_NONE,
      const xcb_get_geometry_reply_t *known_geometry = NULL);
  cairo_surface_t *surface();
};

class CaptureImage
{
  xcb_connection_t *connection = NULL;
  xcb_image_t *image = NULL;
  xcb_shm_segment_info_t shm = {};
  cairo_surface_t *surface = NULL;
  bool attached = false, disabled = false;

  bool create(const CapturePixmap &pixmap);

public:
  ~CaptureImage() { reset(); }
  void reset();
  cairo_surface_t *read(const CapturePixmap &pixmap, bool refresh);
};

void CapturePixmap::reset()
{
  if (pixmap) xcb_free_pixmap(connection, pixmap);
  pixmap = 0;
  width = height = 0;
  connection = NULL;
  screen = NULL;
  format = {};
  image_format = CAIRO_FORMAT_INVALID;
}

static xcb_pixmap_t name_window_pixmap(xcb_connection_t *connection, xcb_window_t window)
{
  const xcb_pixmap_t pixmap = xcb_generate_id(connection);
  xcb_composite_name_window_pixmap(connection, window, pixmap);
  return pixmap;
}

static xcb_get_geometry_reply_t pixmap_geometry(xcb_connection_t *connection, xcb_pixmap_t pixmap)
{
  xcb_get_geometry_reply_t *reply =
      xcb_get_geometry_reply(connection, xcb_get_geometry(connection, pixmap), NULL);
  const xcb_get_geometry_reply_t geometry = reply ? *reply : xcb_get_geometry_reply_t{};
  free(reply);
  return geometry;
}

bool CapturePixmap::update(xcb_connection_t *conn, xcb_window_t window, xcb_pixmap_t next,
    const xcb_get_geometry_reply_t *known_geometry)
{
  if (!conn || xcb_connection_has_error(conn)) return false;
  if (connection != conn) reset();
  connection = conn;
  if (!next) next = name_window_pixmap(conn, window);
  xcb_get_window_attributes_cookie_t attributes_cookie = {};
  if (!format.id) attributes_cookie = xcb_get_window_attributes(conn, window);
  const xcb_get_geometry_reply_t geometry = known_geometry ? *known_geometry : pixmap_geometry(conn, next);
  if (!format.id)
  {
    xcb_get_window_attributes_reply_t *attributes =
        xcb_get_window_attributes_reply(conn, attributes_cookie, NULL);
    const xcb_render_query_pict_formats_reply_t *formats = xcb_render_util_query_formats(conn);
    xcb_render_pictvisual_t *visual =
        attributes && formats ? xcb_render_util_find_visual_format(formats, attributes->visual) : NULL;
    if (visual)
    {
      xcb_render_pictforminfo_t match = {};
      match.id = visual->format;
      xcb_render_pictforminfo_t *info = xcb_render_util_find_format(formats, XCB_PICT_FORMAT_ID, &match, 0);
      if (info) format = *info;
    }
    free(attributes);
    if (format.type == XCB_RENDER_PICT_TYPE_DIRECT && (format.depth == 24 || format.depth == 32) &&
        format.direct.red_shift == 16 && format.direct.red_mask == 0xff && format.direct.green_shift == 8 &&
        format.direct.green_mask == 0xff && format.direct.blue_shift == 0 &&
        format.direct.blue_mask == 0xff &&
        (!format.direct.alpha_mask || (format.direct.alpha_shift == 24 && format.direct.alpha_mask == 0xff)))
      image_format = format.direct.alpha_mask ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24;
  }
  if (!geometry.root || !format.id || geometry.depth != format.depth)
  {
    xcb_free_pixmap(conn, next);
    return false;
  }
  for (xcb_screen_iterator_t i = xcb_setup_roots_iterator(xcb_get_setup(conn)); i.rem; xcb_screen_next(&i))
    if (i.data->root == geometry.root)
    {
      screen = i.data;
      break;
    }
  if (pixmap) xcb_free_pixmap(conn, pixmap);
  pixmap = next;
  width = geometry.width;
  height = geometry.height;
  return screen != NULL;
}

cairo_surface_t *CapturePixmap::surface()
{
  return cairo_xcb_surface_create_with_xrender_format(connection, screen, pixmap, &format, width, height);
}

bool CaptureImage::create(const CapturePixmap &pixmap)
{
  connection = pixmap.connection;
  if (pixmap.image_format == CAIRO_FORMAT_INVALID || pixmap.width <= 0 || pixmap.height <= 0) return false;
  const xcb_query_extension_reply_t *extension = xcb_get_extension_data(connection, &xcb_shm_id);
  if (!extension || !extension->present) return false;
  xcb_shm_query_version_reply_t *version =
      xcb_shm_query_version_reply(connection, xcb_shm_query_version(connection), NULL);
  const bool supported =
      version && (version->major_version > 1 || (version->major_version == 1 && version->minor_version >= 2));
  free(version);
  if (!supported) return false;
  image = xcb_image_create_native(connection, pixmap.width, pixmap.height, XCB_IMAGE_FORMAT_Z_PIXMAP,
      pixmap.format.depth, NULL, ~0U, NULL);
  const unsigned int endian = 1;
  if (!image || image->bpp != 32 || !image->stride || image->stride > INT_MAX ||
      (size_t)image->height > SIZE_MAX / image->stride ||
      image->size != (size_t)image->height * image->stride ||
      image->byte_order != (*(const char *)&endian ? XCB_IMAGE_ORDER_LSB_FIRST : XCB_IMAGE_ORDER_MSB_FIRST))
    return false;
  int fd = memfd_create("swell-plugin", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0) return false;
  if (ftruncate(fd, image->size) < 0 || fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0)
  {
    close(fd);
    return false;
  }
  void *mapping = mmap(NULL, image->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mapping == MAP_FAILED)
  {
    close(fd);
    return false;
  }
  image->data = (uint8_t *)mapping;
  shm.shmaddr = image->data;
  shm.shmseg = xcb_generate_id(connection);
  xcb_generic_error_t *error =
      xcb_request_check(connection, xcb_shm_attach_fd_checked(connection, shm.shmseg, fd, false));
  attached = !error && !xcb_connection_has_error(connection);
  free(error);
  if (!attached) return false;
  surface = cairo_image_surface_create_for_data(
      image->data, pixmap.image_format, image->width, image->height, image->stride);
  return cairo_surface_status(surface) == CAIRO_STATUS_SUCCESS;
}

void CaptureImage::reset()
{
  if (surface) cairo_surface_destroy(surface);
  surface = NULL;
  if (attached) xcb_shm_detach(connection, shm.shmseg);
  attached = false;
  if (image)
  {
    if (image->data) munmap(image->data, image->size);
    xcb_image_destroy(image);
  }
  image = NULL;
  shm = {};
  connection = NULL;
}

cairo_surface_t *CaptureImage::read(const CapturePixmap &pixmap, bool refresh)
{
  if (disabled) return NULL;
  if (image &&
      (connection != pixmap.connection || image->width != pixmap.width || image->height != pixmap.height))
    reset();
  if (image && !refresh) return cairo_surface_reference(surface);
  if (!image && !create(pixmap))
  {
    reset();
    disabled = true;
    return NULL;
  }
  cairo_surface_flush(surface);
  if (!xcb_image_shm_get(connection, pixmap.pixmap, image, shm, 0, 0, ~0U))
  {
    reset();
    disabled = true;
    return NULL;
  }
  cairo_surface_mark_dirty(surface);
  return cairo_surface_reference(surface);
}

class CaptureGL
{
  xcb_connection_t *connection = NULL;
  xcb_sync_fence_t fence = 0;
  EGLContext context = EGL_NO_CONTEXT;
  GLuint texture = 0, framebuffer = 0;
  bool disabled = false;

public:
  ~CaptureGL() { reset(); }
  void reset();
  bool draw(const CapturePixmap &pixmap, int width, int height, int x, int y);
};

struct CaptureDmaBuf
{
  xcb_dri3_buffers_from_pixmap_reply_t *reply = NULL;
  int *fds = NULL;

  ~CaptureDmaBuf()
  {
    if (fds)
      for (int i = 0; i < reply->nfd; ++i) close(fds[i]);
    free(reply);
  }

  bool get(xcb_connection_t *connection, xcb_pixmap_t pixmap, xcb_sync_fence_t &fence)
  {
    if (!connection || xcb_connection_has_error(connection)) return false;
    xcb_generic_error_t *error = NULL;
    if (!fence)
    {
      const xcb_query_extension_reply_t *extension = xcb_get_extension_data(connection, &xcb_dri3_id);
      if (!extension || !extension->present) return false;
      xcb_dri3_query_version_reply_t *version =
          xcb_dri3_query_version_reply(connection, xcb_dri3_query_version(connection, 1, 2), &error);
      bool supported =
          !error && version &&
          (version->major_version > 1 || (version->major_version == 1 && version->minor_version >= 2));
      free(version);
      free(error);
      if (!supported) return false;
      xcb_sync_fence_t id = xcb_generate_id(connection);
      error = xcb_request_check(connection, xcb_sync_create_fence_checked(connection, pixmap, id, true));
      supported = !error && !xcb_connection_has_error(connection);
      free(error);
      if (!supported) return false;
      fence = id;
    }
    xcb_sync_reset_fence(connection, fence);
    xcb_sync_trigger_fence(connection, fence);
    error = NULL;
    reply = xcb_dri3_buffers_from_pixmap_reply(
        connection, xcb_dri3_buffers_from_pixmap(connection, pixmap), &error);
    if (reply) fds = xcb_dri3_buffers_from_pixmap_reply_fds(connection, reply);
    bool supported = !error && reply && reply->nfd > 0 && reply->nfd <= 4;
    free(error);
    return supported;
  }

  EGLImageKHR import(EGLDisplay display)
  {
    if (!epoxy_has_egl_extension(display, "EGL_EXT_image_dma_buf_import")) return EGL_NO_IMAGE_KHR;
    const bool modifiers = epoxy_has_egl_extension(display, "EGL_EXT_image_dma_buf_import_modifiers");
    if (!modifiers && reply->modifier != DRM_FORMAT_MOD_INVALID && reply->modifier != DRM_FORMAT_MOD_LINEAR)
      return EGL_NO_IMAGE_KHR;
    const uint32_t *strides = xcb_dri3_buffers_from_pixmap_strides(reply);
    const uint32_t *offsets = xcb_dri3_buffers_from_pixmap_offsets(reply);
    static const EGLint planes[][5] = {
        {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
            EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
            EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
            EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
            EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT}};
    EGLint attrs[6 + 4 * 10 + 1] = {EGL_WIDTH, reply->width, EGL_HEIGHT, reply->height,
        EGL_LINUX_DRM_FOURCC_EXT, (EGLint)DRM_FORMAT_XRGB8888};
    int count = 6;
    for (int i = 0; i < reply->nfd; ++i)
    {
      if (strides[i] > INT_MAX || offsets[i] > INT_MAX) return EGL_NO_IMAGE_KHR;
      attrs[count++] = planes[i][0];
      attrs[count++] = fds[i];
      attrs[count++] = planes[i][1];
      attrs[count++] = offsets[i];
      attrs[count++] = planes[i][2];
      attrs[count++] = strides[i];
      if (modifiers && reply->modifier != DRM_FORMAT_MOD_INVALID)
      {
        attrs[count++] = planes[i][3];
        attrs[count++] = reply->modifier;
        attrs[count++] = planes[i][4];
        attrs[count++] = reply->modifier >> 32;
      }
    }
    attrs[count] = EGL_NONE;
    return eglCreateImageKHR(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
  }
};

void CaptureGL::reset()
{
  if (fence && connection)
  {
    xcb_sync_destroy_fence(connection, fence);
    xcb_flush(connection);
  }
  fence = 0;
  connection = NULL;
  if (context != EGL_NO_CONTEXT && context == eglGetCurrentContext())
  {
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &texture);
  }
  context = EGL_NO_CONTEXT;
  texture = framebuffer = 0;
}

bool CaptureGL::draw(const CapturePixmap &pixmap, int width, int height, int x, int y)
{
  if (disabled || pixmap.image_format == CAIRO_FORMAT_INVALID) return false;
  const EGLContext current = eglGetCurrentContext();
  const EGLDisplay display = eglGetCurrentDisplay();
  if (current == EGL_NO_CONTEXT || display == EGL_NO_DISPLAY) return false;
  if (context != EGL_NO_CONTEXT && context != current)
  {
    disabled = true;
    return false;
  }
  context = current;
  connection = pixmap.connection;
  CaptureDmaBuf buffer;
  const int w = pixmap.width, h = pixmap.height;
  bool success =
      buffer.get(connection, pixmap.pixmap, fence) && buffer.reply->width == w && buffer.reply->height == h &&
      buffer.reply->bpp == 32 && buffer.reply->depth == pixmap.format.depth &&
      epoxy_gl_version() >= (epoxy_is_desktop_gl() ? 32 : 30) && epoxy_has_gl_extension("GL_OES_EGL_image");
  if (success)
  {
    EGLImageKHR image = buffer.import(display);
    success = image != EGL_NO_IMAGE_KHR;
    if (success)
    {
      if (!texture)
      {
        glGenTextures(1, &texture);
        glGenFramebuffers(1, &framebuffer);
      }
      glBindTexture(GL_TEXTURE_2D, texture);
      glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
      eglDestroyImageKHR(display, image);
      glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
      glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
      success = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
      if (success)
      {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glDrawBuffer(GL_BACK);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        const int copy_width = min(width, w - x), copy_height = min(height, h - y);
        if (copy_width > 0 && copy_height > 0)
          glBlitFramebuffer(x, y, x + copy_width, y + copy_height, 0, height, copy_width,
              height - copy_height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
      }
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      success = success && glGetError() == GL_NO_ERROR;
    }
  }
  if (!success)
  {
    reset();
    disabled = true;
  }
  return success;
}

static void xw_size(HWND hwnd);

struct Capture
{
  CapturePixmap pixmap;
  CaptureImage image;
  CaptureGL gl;
  cairo_device_t *cairo_device = NULL;
  xcb_connection_t *connection = NULL;
  xcb_window_t parent_win = 0, plugin_win = 0, gui_win = 0;
  uint32_t sequence = 0;
  bool pixmap_dirty = true;
  SWELL_WaylandView *view = NULL;
  HWND hwnd = NULL;
  xcb_damage_damage_t damage = 0;
  SWELL_WaylandView *popup_canvas = NULL;
  bool pointer_aligned = false;
  cairo_rectangle_int_t monitor_bounds = {};
  RECT canvas = {};
  int native_x = 0, native_y = 0;
  int source_x = 0, source_y = 0;
  xcb_window_t root_popup = 0;
  uint32_t canvas_buttons = 0, view_buttons = 0;
  POINT press_position = {};
  xcb_window_t press_window = XCB_NONE;
  bool canvas_plugin_cursor = false, monitor_pending = false;
  POINT pressed_offset = {};

  struct PopupWin
  {
    xcb_window_t x11_win = 0;
    CapturePixmap pixmap;
    CaptureImage image;
    bool pixmap_dirty = true;
    xcb_pixmap_t pending_pixmap = XCB_NONE;
    xcb_get_geometry_reply_t pending_geometry = {};
    RECT dirty_rect = {}, pending_rect = {};
    int x = 0, y = 0, w = 0, h = 0, border = 0;
    xcb_damage_damage_t damage = 0;
    bool xembed = false;
    POINT offset = {};
    WDL_TypedBuf<xcb_rectangle_t> shape, input;

    RECT bounds() const { return {x - border, y - border, x + w + border, y + h + border}; }
  };
  WDL_PtrList_DeleteOnDestroy<PopupWin> popups;

  struct ModalWin
  {
    Capture *cap = NULL;
    xcb_window_t x11_win = 0;
    CapturePixmap pixmap;
    CaptureImage image;
    bool pixmap_dirty = true;
    SWELL_WaylandView *view = NULL;
    bool fullscreen = false;
    uint32_t buttons = 0;
    xcb_damage_damage_t damage = 0;
  };
  WDL_PtrList_DeleteOnDestroy<ModalWin> modals;
};

struct XWaylandBridge
{
  struct SWELL_VST3Parent *native = NULL;
  xcb_connection_t *connection = NULL;
  xcb_window_t parent = 0;
  xcb_atom_t monitor = XCB_NONE;
  cairo_rectangle_int_t monitor_bounds = {};
  Capture *cap = NULL;
  GSource *event_source = NULL;
  SWELL_WaylandView *view = NULL;
  HWND host = NULL;
  int source_x = 0, source_y = 0;
  bool placed = false, has_last_size_pos = false, external_gl = false;
  RECT last_size_pos = {};
};

static WDL_KeyedArray<xcb_window_t, Capture *> g_captures;
static WDL_KeyedArray<HWND, XWaylandBridge *> g_bridges;
static Capture *g_active_capture = NULL;
static int g_damage_event_base = -1, g_shape_event_base = -1, g_cursor_event_base = -1, g_randr_event = -1;

static xcb_connection_t *wm_connection()
{
  return g_wm ? g_wm->connection() : NULL;
}

static const char *cursor_font_name(const xcb_xfixes_get_cursor_image_and_name_reply_t *image)
{
  struct CursorGlyph
  {
    unsigned glyph;
    const char *name;
    int width = 0, height = 0, xhot = 0, yhot = 0;
    WDL_TypedBuf<uint32_t> pixels;
    CursorGlyph(unsigned g, const char *n) : glyph(g), name(n) {}
  };
  static CursorGlyph shapes[] = {
    {XC_left_ptr, "left_ptr"}, {XC_arrow, "arrow"}, {XC_top_left_arrow, "top_left_arrow"},
    {XC_hand1, "hand1"}, {XC_hand2, "hand2"}, {XC_xterm, "xterm"}, {XC_watch, "watch"},
    {XC_cross, "cross"}, {XC_crosshair, "crosshair"}, {XC_fleur, "fleur"},
    {XC_question_arrow, "question_arrow"}, {XC_sb_h_double_arrow, "sb_h_double_arrow"},
    {XC_sb_v_double_arrow, "sb_v_double_arrow"}, {XC_top_side, "top_side"},
    {XC_bottom_side, "bottom_side"}, {XC_left_side, "left_side"}, {XC_right_side, "right_side"},
    {XC_top_left_corner, "top_left_corner"}, {XC_top_right_corner, "top_right_corner"},
    {XC_bottom_left_corner, "bottom_left_corner"}, {XC_bottom_right_corner, "bottom_right_corner"}
  };
  static bool initialized;
  if (!initialized)
  {
    initialized = true;
    xcb_connection_t *connection = wm_connection();
    const xcb_font_t font = xcb_generate_id(connection);
    xcb_generic_error_t *error =
        xcb_request_check(connection, xcb_open_font_checked(connection, font, 6, "cursor"));
    if (error)
    {
      free(error);
      return NULL;
    }
    xcb_query_font_reply_t *reply = xcb_query_font_reply(connection, xcb_query_font(connection, font), NULL);
    if (reply && !reply->min_byte1 && !reply->max_byte1)
      for (auto &shape : shapes)
      {
        const unsigned index = shape.glyph + 1 - reply->min_char_or_byte2;
        if (index >= reply->char_infos_len) continue;
        const xcb_charinfo_t &metrics = xcb_query_font_char_infos(reply)[index];
        shape.xhot = wdl_max(0, -metrics.left_side_bearing);
        shape.yhot = wdl_max(0, metrics.ascent);
        shape.width = shape.xhot + wdl_max(0, metrics.right_side_bearing);
        shape.height = shape.yhot + wdl_max(0, metrics.descent);
        if (!shape.width || !shape.height) continue;
        for (int mask = 0; mask < 2; ++mask)
        {
          const xcb_pixmap_t pixmap = xcb_generate_id(connection);
          const xcb_gcontext_t gc = xcb_generate_id(connection);
          xcb_create_pixmap(connection, 1, pixmap, swell_xcb_screen(connection)->root,
              shape.width, shape.height);
          const uint32_t values[] = {0, font};
          xcb_create_gc(connection, gc, pixmap, XCB_GC_FOREGROUND | XCB_GC_FONT, values);
          const xcb_rectangle_t rect = {0, 0, (uint16_t)shape.width, (uint16_t)shape.height};
          xcb_poly_fill_rectangle(connection, pixmap, gc, 1, &rect);
          const uint32_t foreground = 1;
          xcb_change_gc(connection, gc, XCB_GC_FOREGROUND, &foreground);
          const uint8_t text[] = {1, 0, 0, (uint8_t)(shape.glyph + mask)};
          xcb_poly_text_16(connection, pixmap, gc, shape.xhot, shape.yhot, sizeof(text), text);
          xcb_image_t *bits = xcb_image_get(
              connection, pixmap, 0, 0, shape.width, shape.height, 1, XCB_IMAGE_FORMAT_Z_PIXMAP);
          xcb_free_gc(connection, gc);
          xcb_free_pixmap(connection, pixmap);
          if (!bits)
          {
            shape.pixels.Resize(0);
            break;
          }
          if (!mask && !shape.pixels.ResizeOK(shape.width * shape.height))
          {
            xcb_image_destroy(bits);
            break;
          }
          for (int y = 0; y < shape.height; ++y)
            for (int x = 0; x < shape.width; ++x)
            {
              uint32_t &pixel = shape.pixels.Get()[(size_t)y * shape.width + x];
              const bool set = xcb_image_get_pixel(bits, x, y);
              if (!mask)
                pixel = set ? 0xff000000 : 0xffffffff;
              else if (!set)
                pixel = 0;
            }
          xcb_image_destroy(bits);
        }
      }
    free(reply);
    xcb_close_font(connection, font);
  }
  for (const auto &shape : shapes)
    if (shape.pixels.GetSize() && image->width == shape.width && image->height == shape.height &&
        image->xhot == shape.xhot && image->yhot == shape.yhot &&
        !memcmp(xcb_xfixes_get_cursor_image_and_name_cursor_image(image), shape.pixels.Get(),
            shape.pixels.GetSize() * sizeof(uint32_t)))
      return shape.name;
  return NULL;
}

static void update_view_cursor(SWELL_WaylandView *view, bool plugin_cursor = true)
{
  if (g_cursor_event_base < 0 || !swell_wayland_view_has_pointer(view)) return;
  if (!plugin_cursor)
  {
    swell_wayland_view_set_cursor(view, "default", NULL, 0, 0, 0, 0);
    return;
  }
  xcb_xfixes_get_cursor_image_and_name_reply_t *image = xcb_xfixes_get_cursor_image_and_name_reply(
      wm_connection(), xcb_xfixes_get_cursor_image_and_name(wm_connection()), NULL);
  if (!image) return;
  WDL_FastString name;
  name.SetRaw(xcb_xfixes_get_cursor_image_and_name_name(image), image->nbytes);
  if (!name.GetLength())
    if (const char *standard = cursor_font_name(image)) name.Set(standard);
  swell_wayland_view_set_cursor(view, name.Get(), xcb_xfixes_get_cursor_image_and_name_cursor_image(image),
      image->width, image->height, image->xhot, image->yhot);
  free(image);
}

static void invalidate_view(SWELL_WaylandView *view, int x, int y, int w, int h)
{
  if (!view) return;
  RECT r = {x, y, x + w, y + h};
  swell_wayland_view_invalidate(view, &r);
}

static void set_active_capture(Capture *c)
{
  g_active_capture = c;
  if (g_wm) g_wm->set_active_window(c ? (c->gui_win ? c->gui_win : c->plugin_win) : XCB_NONE);
}

static Capture *capture_for_hwnd(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  return bridge ? bridge->cap : NULL;
}

static xcb_damage_damage_t create_damage(xcb_window_t window)
{
  if (g_damage_event_base < 0) return 0;
  xcb_connection_t *connection = wm_connection();
  xcb_damage_damage_t damage = xcb_generate_id(connection);
  xcb_damage_create(connection, damage, window, XCB_DAMAGE_REPORT_LEVEL_BOUNDING_BOX);
  xcb_flush(connection);
  return damage;
}

static void forward_modifiers(xcb_connection_t *connection, int state)
{
  xcb_xkb_latch_lock_state(
      connection, XCB_XKB_ID_USE_CORE_KBD, 0xff, state & 0xff, true, (state >> 13) & 3, 0, false, 0);
}

static void fake_motion(xcb_connection_t *connection, int x, int y, int state = -1)
{
  if (state >= 0) forward_modifiers(connection, state);
  xcb_test_fake_input(
      connection, XCB_MOTION_NOTIFY, 0, XCB_CURRENT_TIME, swell_xcb_screen(connection)->root, x, y, 0);
}

static void fake_button(xcb_connection_t *connection, int button, bool press)
{
  xcb_test_fake_input(
      connection, press ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE, button, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
}

static void forward_key(xcb_connection_t *connection, xcb_window_t window, int keycode, int state, bool press)
{
  xcb_key_press_event_t event = {};
  event.response_type = press ? XCB_KEY_PRESS : XCB_KEY_RELEASE;
  event.event = window;
  event.root = swell_xcb_screen(connection)->root;
  event.detail = keycode;
  event.state = state;
  event.same_screen = true;
  xcb_send_event(connection, false, window, XCB_EVENT_MASK_NO_EVENT, (const char *)&event);
  xcb_flush(connection);
}

static xcb_window_t first_child(xcb_connection_t *connection, xcb_window_t window)
{
  xcb_query_tree_reply_t *tree =
      xcb_query_tree_reply(connection, xcb_query_tree(connection, window), NULL);
  xcb_window_t child =
      tree && xcb_query_tree_children_length(tree) ? xcb_query_tree_children(tree)[0] : XCB_NONE;
  free(tree);
  return child;
}

static void update_gui_window(Capture *c)
{
  xcb_window_t gui = first_child(c->connection, c->plugin_win);
  if (!gui) gui = c->plugin_win;
  if (gui == c->gui_win) return;
  auto old = g_captures.Get(c->gui_win);
  if (c->gui_win != c->plugin_win && old != NULL && old == c) g_captures.Delete(c->gui_win);
  c->gui_win = gui;
  g_captures.Insert(gui, c);
}

static void register_capture(Capture *c)
{
  g_captures.Insert(c->parent_win, c);
  g_captures.Insert(c->plugin_win, c);
  if (c->gui_win) g_captures.Insert(c->gui_win, c);
}

static void unregister_capture(Capture *c)
{
  for (int i = g_captures.GetSize() - 1; i >= 0; --i)
    if (g_captures.Enumerate(i) == c) g_captures.DeleteByIndex(i);
}

static Capture *find_capture(xcb_window_t w)
{
  return g_captures.Get(w);
}

static bool update_pixmap(Capture *c)
{
  if (!c || !c->connection || !c->plugin_win) return false;

  if (!c->pixmap.update(c->connection, c->plugin_win)) return false;
  c->pixmap_dirty = false;
  return true;
}

static void refresh_pixmap(Capture *c)
{
  if (!c) return;
  c->pixmap_dirty = true;
  if (c->view) swell_wayland_view_invalidate(c->view);
}

static cairo_surface_t *read_pixels(Capture *c, CapturePixmap &pixmap, CaptureImage &image, bool refresh)
{
  cairo_surface_t *surface = image.read(pixmap, refresh);
  if (!surface)
  {
    surface = pixmap.surface();
    if (!c->cairo_device) c->cairo_device = cairo_device_reference(cairo_surface_get_device(surface));
  }
  return surface;
}

static xcb_window_t s_pointer_window;
static bool s_pointer_parked;

static void park_pointer(int x, int y)
{
  if (!wm_connection()) return;
  if (!s_pointer_window)
  {
    const uint32_t values[] = {true, XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE};
    s_pointer_window = xcb_generate_id(wm_connection());
    xcb_create_window(wm_connection(), XCB_COPY_FROM_PARENT, s_pointer_window,
        swell_xcb_screen(wm_connection())->root, x, y, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY,
        XCB_COPY_FROM_PARENT, XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, values);
  }
  const uint32_t position[] = {(uint32_t)x, (uint32_t)y};
  xcb_configure_window(
      wm_connection(), s_pointer_window, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, position);
  swell_xcb_raise(wm_connection(), s_pointer_window);
  xcb_map_window(wm_connection(), s_pointer_window);
  fake_motion(wm_connection(), x, y);
  swell_xcb_sync(wm_connection());
  s_pointer_parked = true;
}

static void resume_pointer()
{
  if (!s_pointer_parked) return;
  xcb_unmap_window(wm_connection(), s_pointer_window);
  swell_xcb_sync(wm_connection());
  s_pointer_parked = false;
}

static void raise_window(xcb_window_t window)
{
  for (const auto &kv : g_captures)
  {
    const Capture *c = kv.val;
    if (kv.key != c->parent_win) continue;
    if (c->popups.GetSize()) return;
  }
  swell_xcb_raise(wm_connection(), window);
}

static void forward_motion(Capture *c, int x, int y, int state)
{
  resume_pointer();
  raise_window(c->parent_win);
  int rx = 0, ry = 0;
  swell_xcb_translate(wm_connection(), c->plugin_win, swell_xcb_screen(c->connection)->root, x, y, &rx, &ry);
  fake_motion(c->connection, rx, ry, state);
}

static void update_popup_shape(Capture::PopupWin &popup)
{
  xcb_connection_t *connection = wm_connection();
  const int border = popup.border;
  xcb_window_t window = popup.x11_win;
  if (border)
  {
    window = xcb_generate_id(connection);
    xcb_create_window(connection, 0, window, g_wm->host_focus_window(), 0, 0, 1, 1, 0,
        XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, NULL);
    xcb_shape_combine(connection, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_SHAPE_SK_INPUT,
        window, 0, 0, popup.x11_win);
  }
  const auto input = xcb_shape_get_rectangles(connection, window, XCB_SHAPE_SK_INPUT);
  if (border) xcb_destroy_window(connection, window);
  const xcb_xfixes_region_t bounds = xcb_generate_id(connection);
  xcb_xfixes_create_region_from_window(connection, bounds, popup.x11_win, XCB_SHAPE_SK_BOUNDING);
  const auto bounding = xcb_xfixes_fetch_region(connection, bounds);
  xcb_xfixes_destroy_region(connection, bounds);
  xcb_xfixes_fetch_region_reply_t *shape = xcb_xfixes_fetch_region_reply(connection, bounding, NULL);
  popup.shape.Resize(0);
  if (shape)
    popup.shape.Add(xcb_xfixes_fetch_region_rectangles(shape), xcb_xfixes_fetch_region_rectangles_length(shape));
  free(shape);
  xcb_shape_get_rectangles_reply_t *reply = xcb_shape_get_rectangles_reply(connection, input, NULL);
  popup.input.Resize(0);
  if (reply)
  {
    const xcb_rectangle_t *rects = xcb_shape_get_rectangles_rectangles(reply);
    const int count = xcb_shape_get_rectangles_rectangles_length(reply);
    for (const auto &b : popup.shape)
      for (int i = 0; i < count; ++i)
      {
        const xcb_rectangle_t &r = rects[i];
        const int left = wdl_max(-border, wdl_max(b.x, r.x)), top = wdl_max(-border, wdl_max(b.y, r.y));
        const int right = wdl_min(popup.w + border, wdl_min(b.x + b.width, r.x + r.width));
        const int bottom = wdl_min(popup.h + border, wdl_min(b.y + b.height, r.y + r.height));
        if (right > left && bottom > top)
          popup.input.Add({(int16_t)left, (int16_t)top, (uint16_t)(right - left), (uint16_t)(bottom - top)});
      }
  }
  free(reply);
}

static bool has_input_popup(const Capture *c)
{
  if (!c->popup_canvas) return false;
  const RECT &rect = c->canvas;
  for (int popup_idx = 0; popup_idx < c->popups.GetSize(); ++popup_idx)
  {
    const Capture::PopupWin &p = *c->popups.Get(popup_idx);
    const int x = p.x + p.offset.x, y = p.y + p.offset.y;
    if (x - p.border < rect.right && x + p.w + p.border > rect.left &&
        y - p.border < rect.bottom && y + p.h + p.border > rect.top && p.input.GetSize())
      return true;
  }
  return false;
}

static uint32_t capture_buttons(const Capture *c)
{
  uint32_t buttons = c->view_buttons | c->canvas_buttons;
  for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
  {
    const Capture::ModalWin &m = *c->modals.Get(modal_idx);
    buttons |= m.buttons;
  }
  return buttons;
}

static const Capture::PopupWin *popup_at(const Capture *c, int x, int y)
{
  for (int i = c->popups.GetSize() - 1; i >= 0; --i)
  {
    const auto *p = c->popups.Get(i);
    const int px = x - p->x - p->offset.x, py = y - p->y - p->offset.y;
    if (px < -p->border || px >= p->w + p->border || py < -p->border || py >= p->h + p->border) continue;
    for (const auto &r : p->input)
      if (px >= r.x && px < r.x + r.width && py >= r.y && py < r.y + r.height) return p;
  }
  return NULL;
}

static void update_canvas_cursor(Capture *c, bool force = false)
{
  POINT point;
  if (!swell_wayland_view_has_pointer(c->popup_canvas, &point)) return;
  point.x += c->canvas.left;
  point.y += c->canvas.top;
  RECT editor;
  swell_wayland_view_rect(!c->modals.GetSize() ? c->view : c->modals.GetLast()->view, &editor);
  if (c->modals.GetSize()) OffsetRect(&editor, -editor.left, -editor.top);
  const bool plugin_cursor = popup_at(c, point.x, point.y) ||
      capture_buttons(c) || PtInRect(&editor, point);
  if (plugin_cursor != c->canvas_plugin_cursor || force)
  {
    c->canvas_plugin_cursor = plugin_cursor;
    update_view_cursor(c->popup_canvas, plugin_cursor);
  }
}

static const Capture::PopupWin *adjacent_menu(const Capture *c, const Capture::PopupWin &p, int count)
{
  const RECT r = p.bounds();
  const Capture::PopupWin *nearest = NULL;
  int distance = INT_MAX;
  while (count > 0)
  {
    const auto *m = c->popups.Get(--count);
    if (!m->input.GetSize()) continue;
    const RECT b = m->bounds();
    const int dx = wdl_max(r.left, b.left) - wdl_min(r.right, b.right);
    const int dy = wdl_max(r.top, b.top) - wdl_min(r.bottom, b.bottom);
    const int d = dx == 0 ? dy : dy == 0 ? dx : wdl_max(dx, 0) + wdl_max(dy, 0);
    if (d < distance)
    {
      nearest = m;
      distance = d;
    }
  }
  return nearest;
}

static POINT popup_offset(const Capture *c, const Capture::PopupWin &p, const RECT &monitor, int index)
{
  const RECT r = p.bounds(), &canvas = c->canvas;
  const int w = r.right - r.left, h = r.bottom - r.top;
  RECT visible;
  if (!IntersectRect(&visible, &monitor, &r)) return {};
  const bool shadow = !p.input.GetSize();
  if (!shadow && (p.input.GetSize() != 1 || p.input.Get()[0].width != w || p.input.Get()[0].height != h))
    return {};
  const auto *parent = adjacent_menu(c, p, shadow ? c->popups.GetSize() : index);
  POINT offset = parent ? parent->offset : POINT{};
  if (shadow) return offset;
  int left = r.left + offset.x, top = r.top + offset.y;
  if (parent)
  {
    RECT b = parent->bounds();
    OffsetRect(&b, offset.x, offset.y);
    if (left + w > canvas.right && left >= (b.left + b.right) / 2 && b.left - w >= canvas.left)
      left = b.left - w;
    else if (left < canvas.left && left + w <= (b.left + b.right) / 2 && b.right + w <= canvas.right)
      left = b.right;
  }
  return {wdl_max(canvas.left, wdl_min(left, canvas.right - w)) - r.left,
      wdl_max(canvas.top, wdl_min(top, canvas.bottom - h)) - r.top};
}

static void fit_canvas_popups(Capture *c)
{
  const auto &m = c->monitor_bounds;
  RECT monitor = {m.x, m.y, m.x + m.width, m.y + m.height};
  OffsetRect(&monitor, c->native_x, c->native_y);
  for (int shadows = 0; shadows <= 1; ++shadows)
    for (int i = 0; i < c->popups.GetSize(); ++i)
    {
      auto &p = *c->popups.Get(i);
      if ((!p.input.GetSize()) != shadows) continue;
      const POINT offset = popup_offset(c, p, monitor, i);
      if (offset.x == p.offset.x && offset.y == p.offset.y) continue;
      RECT next = p.bounds(), old = next;
      OffsetRect(&old, p.offset.x, p.offset.y);
      OffsetRect(&next, offset.x, offset.y);
      p.offset = offset;
      UnionRect(&next, &old, &next);
      invalidate_view(c->popup_canvas, next.left - c->canvas.left, next.top - c->canvas.top,
          next.right - next.left, next.bottom - next.top);
    }
}

static void canvas_update_input(Capture *c)
{
  if (!c->popup_canvas) return;
  fit_canvas_popups(c);
  update_canvas_cursor(c);
  const bool dragging = capture_buttons(c);
  const bool input = has_input_popup(c);
  if (!dragging || input)
  {
    swell_wayland_view_set_input(c->popup_canvas, input);
    return;
  }
  RECT canvas, editor;
  swell_wayland_view_rect(c->popup_canvas, &canvas);
  swell_wayland_view_rect(!c->modals.GetSize() ? c->view : c->modals.GetLast()->view, &editor);
  if (c->modals.GetSize()) OffsetRect(&editor, -editor.left, -editor.top);
  if (!IntersectRect(&editor, &editor, &canvas))
  {
    swell_wayland_view_set_input(c->popup_canvas, true);
    return;
  }
  OffsetRect(&editor, -canvas.left, -canvas.top);
  const int width = canvas.right - canvas.left, height = canvas.bottom - canvas.top;
  const RECT rects[] = {{0, 0, width, editor.top}, {0, editor.top, editor.left, editor.bottom},
      {editor.right, editor.top, width, editor.bottom}, {0, editor.bottom, width, height}};
  swell_wayland_view_set_input_region(c->popup_canvas, rects, 4);
}

static void leave_pointer(Capture *c, xcb_window_t window, int state)
{
  if ((state & (XCB_BUTTON_MASK_1 | XCB_BUTTON_MASK_2 | XCB_BUTTON_MASK_3 | XCB_BUTTON_MASK_4 |
                   XCB_BUTTON_MASK_5)) ||
      has_input_popup(c))
    return;
  xcb_query_pointer_reply_t *pointer = xcb_query_pointer_reply(
      c->connection, xcb_query_pointer(c->connection, swell_xcb_screen(c->connection)->root), NULL);
  if (pointer)
  {
    if (pointer->child == window)
      park_pointer(0, 0);
    else
      park_pointer(pointer->root_x, pointer->root_y);
    free(pointer);
  }
}

bool xw_bridge_raise_modals()
{
  bool any = false;
  for (const auto &kv : g_captures)
  {
    Capture *c = kv.val;
    if (kv.key != c->parent_win || !c->hwnd) continue;
    for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
    {
      Capture::ModalWin &m = *c->modals.Get(modal_idx);
      if (m.view)
      {
        raise_window(m.x11_win);
        swell_wayland_view_present(m.view);
        any = true;
      }
    }
  }
  if (any && wm_connection()) xcb_flush(wm_connection());
  return any;
}

static xcb_window_t input_focus_in(xcb_connection_t *connection, xcb_window_t parent)
{
  xcb_get_input_focus_reply_t *reply =
      xcb_get_input_focus_reply(connection, xcb_get_input_focus(connection), NULL);
  const xcb_window_t focus = reply ? reply->focus : XCB_NONE;
  free(reply);
  xcb_window_t window = focus;
  for (int depth = 0; window > XCB_INPUT_FOCUS_POINTER_ROOT && depth < 64; ++depth)
  {
    if (window == parent) return focus;
    xcb_query_tree_reply_t *tree =
        xcb_query_tree_reply(connection, xcb_query_tree(connection, window), NULL);
    window = tree ? tree->parent : XCB_NONE;
    free(tree);
  }
  return XCB_NONE;
}

static void restore_input_focus(
    xcb_connection_t *connection, xcb_window_t window, xcb_window_t fallback = XCB_NONE)
{
  if (!input_focus_in(connection, window))
    xcb_set_input_focus(connection, XCB_INPUT_FOCUS_PARENT, fallback ? fallback : window, XCB_CURRENT_TIME);
}

static void send_scroll(xcb_connection_t *connection, int x, int y)
{
  while (x)
  {
    const int button = x < 0 ? 6 : 7;
    fake_button(connection, button, true);
    fake_button(connection, button, false);
    x += x < 0 ? 1 : -1;
  }
  while (y)
  {
    const int button = y < 0 ? 4 : 5;
    fake_button(connection, button, true);
    fake_button(connection, button, false);
    y += y < 0 ? 1 : -1;
  }
}

static void update_xembed(Capture *c)
{
  const int mapped = g_wm->xembed_mapped(c->plugin_win);
  if (mapped < 0) return;
  if (mapped)
    xcb_map_window(c->connection, c->plugin_win);
  else
  {
    xcb_unmap_window(c->connection, c->plugin_win);
    c->pixmap.reset();
  }
  refresh_pixmap(c);
  xcb_flush(c->connection);
}

static Capture *setup_capture(
    xcb_connection_t *connection, xcb_window_t parent_win, xcb_window_t plugin_win, HWND hwnd)
{
  const uint32_t events =
      XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE;
  xcb_void_cookie_t subscription =
      xcb_change_window_attributes_checked(wm_connection(), plugin_win, XCB_CW_EVENT_MASK, &events);
  xcb_query_tree_reply_t *tree =
      xcb_query_tree_reply(wm_connection(), xcb_query_tree(wm_connection(), plugin_win), NULL);
  xcb_generic_error_t *error = xcb_request_check(wm_connection(), subscription);
  const bool valid = tree && tree->parent == parent_win && !error;
  free(tree);
  free(error);
  if (!valid) return NULL;

  Capture *c = new Capture();
  c->connection = connection;
  c->parent_win = parent_win;
  c->plugin_win = plugin_win;
  c->sequence = subscription.sequence;
  c->hwnd = hwnd;

  xcb_xfixes_change_save_set(connection, XCB_SET_MODE_INSERT, XCB_XFIXES_SAVE_SET_TARGET_ROOT,
      XCB_XFIXES_SAVE_SET_MAPPING_UNMAP, plugin_win);

  xcb_composite_redirect_window(connection, plugin_win, XCB_COMPOSITE_REDIRECT_AUTOMATIC);
  xcb_map_window(connection, plugin_win);

  update_pixmap(c);

  c->damage = create_damage(plugin_win);

  register_capture(c);
  DEBUG_PRINT("[XW] setup parent=0x%lx plugin=0x%lx (auto-composite, pixmap=0x%lx)\n",
      (unsigned long)parent_win, (unsigned long)plugin_win, (unsigned long)c->pixmap.pixmap);
  return c;
}

static void canvas_remove_popup(Capture *c, xcb_window_t window);
static void modal_remove(Capture *c, xcb_window_t window);
static void dismiss_popups(Capture *c);

static int mouse_button(UINT msg, bool &pressed)
{
  pressed = msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK || msg == WM_MBUTTONDOWN ||
            msg == WM_MBUTTONDBLCLK || msg == WM_RBUTTONDOWN || msg == WM_RBUTTONDBLCLK;
  switch (msg)
  {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
      return 1;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
      return 2;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
      return 3;
  }
  return 0;
}

static bool editor_draw(SWELL_WaylandView *view, void *data, cairo_t *cr)
{
  Capture *c = capture_for_hwnd((HWND)data);
  const bool refresh = c && c->pixmap_dirty;
  if (refresh) update_pixmap(c);
  if (!c || !c->pixmap.pixmap)
  {
    if (cr) return false;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDrawBuffer(GL_BACK);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    return glGetError() == GL_NO_ERROR;
  }
  if (!cr)
  {
    RECT r;
    swell_wayland_view_rect(view, &r);
    if (c->gl.draw(c->pixmap, r.right - r.left, r.bottom - r.top, c->source_x, c->source_y)) return true;
    c->pixmap_dirty = true;
    return false;
  }
  cairo_surface_t *surface = read_pixels(c, c->pixmap, c->image, refresh);
  if (!surface) return false;
  const bool success = cairo_surface_status(surface) == CAIRO_STATUS_SUCCESS;
  if (success)
  {
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, surface, -c->source_x, -c->source_y);
    cairo_paint(cr);
    if (c->pixmap.image_format == CAIRO_FORMAT_ARGB32)
    {
      cairo_set_operator(cr, CAIRO_OPERATOR_DEST_OVER);
      cairo_set_source_rgb(cr, 0, 0, 0);
      cairo_rectangle(cr, -c->source_x, -c->source_y, c->pixmap.width, c->pixmap.height);
      cairo_fill(cr);
    }
  }
  cairo_surface_destroy(surface);
  return success;
}

static void editor_reset_gl(SWELL_WaylandView *, void *data)
{
  if (Capture *c = capture_for_hwnd((HWND)data))
  {
    c->gl.reset();
    c->pixmap_dirty = true;
  }
}

static void set_editor_buttons(Capture *c, uint32_t buttons)
{
  if ((buttons == 0) != (c->view_buttons == 0))
  {
    const uint32_t mask = buttons ? XCB_EVENT_MASK_BUTTON_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE : 0;
    xcb_change_window_attributes(c->connection, swell_xcb_screen(c->connection)->root, XCB_CW_EVENT_MASK, &mask);
  }
  c->view_buttons = buttons;
}

void xw_bridge_relative_motion(HWND hwnd, int x, int y)
{
  Capture *c = capture_for_hwnd(hwnd);
  if (!c || !c->view_buttons) return;
  xcb_test_fake_input(c->connection, XCB_MOTION_NOTIFY, true, XCB_CURRENT_TIME, XCB_NONE,
      wdl_clamp(x, SHRT_MIN, SHRT_MAX), wdl_clamp(y, SHRT_MIN, SHRT_MAX), 0);
  xcb_flush(c->connection);
}

static bool editor_mouse(SWELL_WaylandView *view, void *data, UINT msg, int x, int y, int wheel, unsigned state)
{
  Capture *c = capture_for_hwnd((HWND)data);
  if (!c || !c->connection) return false;
  if (c->monitor_pending) xw_bridge_update_monitor(c->hwnd);
  x += c->source_x;
  y += c->source_y;
  if (msg == SWELL_WAYLAND_MOUSE_LEAVE)
  {
    leave_pointer(c, c->parent_win, state);
    return true;
  }
  if (msg == WM_MOUSEMOVE && g_wm && g_wm->dnd_has_pending())
  {
    char path[8192];
    g_wm->dnd_take_pending_path(path, sizeof(path));
    if (path[0])
    {
      const xcb_window_t parent = c->parent_win;
      const char *list[] = {path};
      set_editor_buttons(c, 0);
      canvas_update_input(c);
      SWELL_InitiateDragDropOfFileList(c->hwnd, NULL, list, 1, NULL);
      if (find_capture(parent) != c) return true;
      g_wm->dnd_release_source_button(c->connection);
    }
  }
  bool pressed = false;
  const int button = mouse_button(msg, pressed);
  if (button && pressed)
  {
    if (xw_bridge_raise_modals()) return true;
    set_active_capture(c);
    const xcb_window_t parent = c->parent_win;
    SetFocus(c->hwnd);
    if (find_capture(parent) != c) return true;
    restore_input_focus(c->connection, c->parent_win, g_wm->host_focus_window());
    if (!c->view_buttons)
    {
      c->press_position = {x, y};
      c->press_window = XCB_NONE;
    }
  }
  if (!button || pressed) forward_motion(c, x, y, state);
  if (button)
  {
    fake_button(c->connection, button, pressed);
    set_editor_buttons(c, pressed ? c->view_buttons | (1u << button) : c->view_buttons & ~(1u << button));
    canvas_update_input(c);
  }
  else if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL)
  {
    send_scroll(
        c->connection, msg == WM_MOUSEHWHEEL ? wheel / 120 : 0, msg == WM_MOUSEWHEEL ? -wheel / 120 : 0);
  }
  xcb_flush(c->connection);
  if (msg == SWELL_WAYLAND_MOUSE_ENTER) update_view_cursor(view);
  return true;
}

static bool editor_key(
    SWELL_WaylandView *, void *data, bool down, uint32_t code, uint32_t sym, unsigned state)
{
  return xw_bridge_forward_key((HWND)data, code, sym, state, down);
}

static HWND capture_toplevel(const Capture *c)
{
  HWND h = c->hwnd;
  while (h && h->m_parent) h = h->m_parent;
  return h;
}

static void editor_focus(SWELL_WaylandView *, void *data, bool active)
{
  Capture *c = capture_for_hwnd((HWND)data);
  if (!c) return;
  if (active)
  {
    if (g_active_capture && g_active_capture != c &&
        (g_active_capture->modals.GetSize() ||
            (capture_toplevel(g_active_capture) == capture_toplevel(c) && GetFocus() != c->hwnd)))
      return;
    set_active_capture(c);
    raise_window(c->parent_win);
    xcb_flush(wm_connection());
    if (g_wm && !c->modals.GetSize() && !c->popups.GetSize())
    {
      const xcb_window_t focus = input_focus_in(c->connection, c->parent_win);
      if (focus && focus != c->parent_win)
      {
        xcb_set_input_focus(
            c->connection, XCB_INPUT_FOCUS_PARENT, g_wm->host_focus_window(), XCB_CURRENT_TIME);
        xcb_flush(c->connection);
      }
    }
    xw_bridge_raise_modals();
  }
  else if (g_active_capture == c && !c->modals.GetSize() && !c->popups.GetSize())
    set_active_capture(NULL);
}

static const SWELL_WaylandViewCallbacks editor_callbacks = {
    editor_draw, editor_mouse, editor_key, NULL, editor_focus, editor_reset_gl, NULL};

static void cleanup_capture(Capture *c)
{
  if (!c) return;
  for (int button = 1; button < 32; ++button)
    if (c->view_buttons & (1u << button)) fake_button(c->connection, button, false);
  if (c->view_buttons)
  {
    set_editor_buttons(c, 0);
    xcb_flush(c->connection);
    swell_wayland_view_cancel_input(c->view);
  }
  if (g_active_capture == c) set_active_capture(NULL);
  unregister_capture(c);
  while (c->popups.GetSize()) canvas_remove_popup(c, c->popups.GetLast()->x11_win);
  while (c->modals.GetSize()) modal_remove(c, c->modals.GetLast()->x11_win);
  if (c->damage && wm_connection()) xcb_damage_destroy(wm_connection(), c->damage);
  if (wm_connection()) xcb_flush(wm_connection());
  swell_wayland_view_reset_gl(c->view);
  c->gl.reset();
  c->pixmap.reset();
  c->image.reset();
  if (c->cairo_device)
  {
    if (c->connection != wm_connection()) cairo_device_finish(c->cairo_device);
    cairo_device_destroy(c->cairo_device);
  }
  delete c;
}

static void refresh_native_offset(Capture *c)
{
  if (!c || !c->connection || !c->view) return;
  const bool modal = c->modals.GetSize();
  const xcb_window_t origin = modal ? c->modals.GetLast()->x11_win : c->plugin_win;
  int x = 0, y = 0;
  swell_xcb_translate(wm_connection(), origin, swell_xcb_screen(c->connection)->root, 0, 0, &x, &y);
  RECT r = {};
  if (!modal) swell_wayland_view_rect(c->view, &r);
  c->native_x = r.left - (modal ? 0 : c->source_x) - x;
  c->native_y = r.top - (modal ? 0 : c->source_y) - y;
}

static void popup_position(Capture *c, bool align_pointer = false)
{
  if (!c->popup_canvas) return;
  xcb_connection_t *connection = wm_connection();
  RECT r;
  swell_wayland_view_rect(c->popup_canvas, &r);
  const int dx = c->monitor_bounds.x + c->native_x - r.left;
  const int dy = c->monitor_bounds.y + c->native_y - r.top;
  if (align_pointer && (dx || dy))
  {
    const xcb_window_t window = !c->modals.GetSize() ? c->parent_win : c->modals.GetLast()->x11_win;
    const xcb_get_geometry_cookie_t geometry_request = xcb_get_geometry(connection, window);
    const xcb_query_pointer_cookie_t pointer_request = xcb_query_pointer(connection, window);
    xcb_get_geometry_reply_t *geometry = xcb_get_geometry_reply(connection, geometry_request, NULL);
    xcb_query_pointer_reply_t *pointer = xcb_query_pointer_reply(connection, pointer_request, NULL);
    if (geometry)
    {
      const uint32_t position[] = {(uint32_t)(geometry->x + dx), (uint32_t)(geometry->y + dy)};
      xcb_configure_window(connection, window, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, position);
      for (int popup_idx = 0; popup_idx < c->popups.GetSize(); ++popup_idx)
      {
        Capture::PopupWin &p = *c->popups.Get(popup_idx);
        if (!c->pointer_aligned)
        {
          const uint32_t pos[] = {(uint32_t)(p.x - c->native_x + dx), (uint32_t)(p.y - c->native_y + dy)};
          xcb_configure_window(connection, p.x11_win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, pos);
        }
        else
        {
          p.x -= dx;
          p.y -= dy;
        }
      }
      c->native_x -= dx;
      c->native_y -= dy;
      if (!c->pointer_aligned && pointer && g_active_capture == c)
        fake_motion(connection, pointer->root_x + dx, pointer->root_y + dy);
      xcb_flush(connection);
    }
    free(geometry);
    free(pointer);
  }
  if (align_pointer) c->pointer_aligned = true;
  if (memcmp(&c->canvas, &r, sizeof(r)))
  {
    c->canvas = r;
    canvas_update_input(c);
  }
}

static void invalidate_popup(Capture *c, const Capture::PopupWin &p, const RECT *area = NULL)
{
  popup_position(c);
  RECT r = area ? *area : RECT{-p.border, -p.border, p.w + p.border, p.h + p.border};
  OffsetRect(&r, p.x + p.offset.x - c->canvas.left, p.y + p.offset.y - c->canvas.top);
  swell_wayland_view_invalidate(c->popup_canvas, &r);
}

static bool canvas_draw(SWELL_WaylandView *, void *data, cairo_t *cr)
{
  Capture *c = (Capture *)data;
  if (!cr || !c || !c->connection) return false;
  popup_position(c);
  cairo_set_source_rgba(cr, 0, 0, 0, 0);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_paint(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
  double x1, y1, x2, y2;
  cairo_clip_extents(cr, &x1, &y1, &x2, &y2);
  for (int popup_idx = 0; popup_idx < c->popups.GetSize(); ++popup_idx)
  {
    Capture::PopupWin &p = *c->popups.Get(popup_idx);
    const int x = p.x + p.offset.x - c->canvas.left, y = p.y + p.offset.y - c->canvas.top;
    if (x + p.w + p.border <= x1 || x - p.border >= x2 ||
        y + p.h + p.border <= y1 || y - p.border >= y2) continue;
    const bool refresh = p.pixmap_dirty && (p.damage || p.pixmap.update(c->connection, p.x11_win));
    if (refresh) p.pixmap_dirty = false;
    if (!p.pixmap.pixmap) continue;
    cairo_surface_t *surface = read_pixels(c, p.pixmap, p.image, refresh);
    if (!surface) continue;
    cairo_save(cr);
    cairo_rectangle(cr, x - p.border, y - p.border, p.w + 2 * p.border, p.h + 2 * p.border);
    cairo_clip(cr);
    if (g_shape_event_base >= 0)
    {
      for (const auto &r : p.shape) cairo_rectangle(cr, x + r.x, y + r.y, r.width, r.height);
      cairo_clip(cr);
    }
    cairo_set_source_surface(cr, surface, x - p.border, y - p.border);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(surface);
  }
  return true;
}

static bool canvas_mouse(SWELL_WaylandView *, void *data, UINT msg, int x, int y, int wheel, unsigned state)
{
  Capture *c = (Capture *)data;
  if (!c || !c->connection) return false;
  if (msg == SWELL_WAYLAND_MOUSE_LEAVE) return true;
  popup_position(c, msg == WM_MOUSEMOVE && capture_buttons(c));
  x += c->canvas.left;
  y += c->canvas.top;
  bool pressed = false;
  const int button = mouse_button(msg, pressed);
  const auto *p = popup_at(c, x, y);
  if (button && pressed && !p)
  {
    dismiss_popups(c);
    return true;
  }
  if (button && pressed && !c->canvas_buttons) c->pressed_offset = p->offset;
  const POINT offset = c->canvas_buttons ? c->pressed_offset : p ? p->offset : POINT{};
  x -= offset.x;
  y -= offset.y;
  resume_pointer();
  fake_motion(c->connection, x - c->native_x, y - c->native_y, state);
  if (button)
  {
    fake_button(c->connection, button, pressed);
    if (pressed)
      c->canvas_buttons |= 1u << button;
    else
      c->canvas_buttons &= ~(1u << button);
    canvas_update_input(c);
  }
  else if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL)
  {
    send_scroll(
        c->connection, msg == WM_MOUSEHWHEEL ? wheel / 120 : 0, msg == WM_MOUSEWHEEL ? -wheel / 120 : 0);
  }
  xcb_flush(c->connection);
  update_canvas_cursor(c, msg == SWELL_WAYLAND_MOUSE_ENTER);
  return true;
}

static bool capture_key(Capture *c, bool down, uint32_t code, uint32_t sym, unsigned state)
{
  if (!c || !c->connection) return false;
  if (c->monitor_pending) xw_bridge_update_monitor(c->hwnd);
  const xcb_window_t popup = c->root_popup;
  xcb_window_t target = input_focus_in(c->connection, popup ? popup : c->parent_win);
  if (!target && popup)
  {
    if (sym == XKB_KEY_Escape && !g_wm->takes_focus_on_map(popup))
    {
      if (down) dismiss_popups(c);
      return true;
    }
    target = popup;
  }
  if (!target || target == c->parent_win) target = c->gui_win ? c->gui_win : c->plugin_win;
  if (!target) return false;
  forward_key(c->connection, target, code, state, down);
  return true;
}

static bool canvas_key(
    SWELL_WaylandView *, void *data, bool down, uint32_t code, uint32_t sym, unsigned state)
{
  return capture_key((Capture *)data, down, code, sym, state);
}

static void canvas_close(SWELL_WaylandView *, void *data)
{
  dismiss_popups((Capture *)data);
}

static const SWELL_WaylandViewCallbacks canvas_callbacks = {
    canvas_draw, canvas_mouse, canvas_key, canvas_close, NULL, NULL, NULL};
static cairo_rectangle_int_t capture_monitor(
    xcb_connection_t *connection, int width, int height, const char *name, xcb_atom_t *monitor_name)
{
  xcb_atom_t wanted = monitor_name ? *monitor_name : XCB_NONE;
  xcb_intern_atom_cookie_t atom = {};
  const bool lookup = !wanted && name && *name;
  if (lookup) atom = xcb_intern_atom(connection, true, strlen(name), name);
  xcb_screen_t *screen = swell_xcb_screen(connection);
  cairo_rectangle_int_t bounds = {0, 0, screen->width_in_pixels, screen->height_in_pixels};
  xcb_get_geometry_reply_t *geometry =
      xcb_get_geometry_reply(connection, xcb_get_geometry(connection, screen->root), NULL);
  if (geometry)
  {
    bounds.width = geometry->width;
    bounds.height = geometry->height;
    free(geometry);
  }
  xcb_randr_get_monitors_reply_t *reply = xcb_randr_get_monitors_reply(
      connection, xcb_randr_get_monitors(connection, screen->root, true), NULL);
  if (lookup)
  {
    xcb_intern_atom_reply_t *found = xcb_intern_atom_reply(connection, atom, NULL);
    if (found) wanted = found->atom;
    free(found);
  }
  if (!reply) return bounds;
  if (!width || !height)
  {
    width = bounds.width;
    height = bounds.height;
  }
  cairo_rectangle_int_t selected = bounds;
  xcb_atom_t selected_name = XCB_NONE;
  int best = -1;
  for (xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(reply); it.rem;
      xcb_randr_monitor_info_next(&it))
  {
    const int left = max(bounds.x, (int)it.data->x), top = max(bounds.y, (int)it.data->y);
    const int right = min(bounds.x + bounds.width, (int)it.data->x + it.data->width);
    const int bottom = min(bounds.y + bounds.height, (int)it.data->y + it.data->height);
    if (right <= left || bottom <= top) continue;
    cairo_rectangle_int_t candidate = {left, top, right - left, bottom - top};
    if (it.data->name == wanted)
    {
      selected = candidate;
      selected_name = it.data->name;
      break;
    }
    const int distance = abs(candidate.width - width) + abs(candidate.height - height);
    if (best < 0 || distance < best)
    {
      best = distance;
      selected = candidate;
      selected_name = it.data->name;
    }
  }
  free(reply);
  if (monitor_name) *monitor_name = selected_name;
  return selected;
}

static cairo_rectangle_int_t capture_monitor(
    xcb_connection_t *connection, SWELL_WaylandView *view, xcb_atom_t *monitor_name = NULL)
{
  RECT r = {};
  const char *name = view ? swell_wayland_view_output(view, &r) : NULL;
  return capture_monitor(connection, r.right - r.left, r.bottom - r.top, name, monitor_name);
}

static void create_popup_canvas(Capture *c)
{
  if (c->popup_canvas) return;
  c->pointer_aligned = false;
  SWELL_WaylandView *parent = !c->modals.GetSize() ? c->view : c->modals.GetLast()->view;
  if (!parent) return;
  XWaylandBridge *bridge = c->modals.GetSize() ? NULL : g_bridges.Get(c->hwnd);
  RECT output;
  const char *name = swell_wayland_view_output(parent, &output);
  const int width = output.right - output.left, height = output.bottom - output.top;
  c->monitor_bounds = capture_monitor(c->connection, width, height, name, bridge ? &bridge->monitor : NULL);
  const int x = c->monitor_bounds.x + c->native_x, y = c->monitor_bounds.y + c->native_y;
  c->canvas = {x, y, x + width, y + height};
  c->popup_canvas =
      swell_wayland_view_create(c->hwnd, parent, &c->canvas, SWELL_WAYLAND_POPUP, &canvas_callbacks, c);
}

static void canvas_remove_popup(Capture *c, xcb_window_t window)
{
  if (!c) return;
  for (int i = c->popups.GetSize() - 1; i >= 0; --i)
  {
    Capture::PopupWin *popup = c->popups.Get(i);
    if (popup->x11_win != window) continue;
    if (popup->pending_pixmap) xcb_free_pixmap(c->connection, popup->pending_pixmap);
    if (popup->damage && wm_connection()) xcb_damage_destroy(wm_connection(), popup->damage);
    c->popups.Delete(i, true);
  }
  if (c->root_popup == window) c->root_popup = XCB_NONE;
  if (!c->popups.GetSize())
  {
    for (int button = 1; button < 32; ++button)
      if (c->canvas_buttons & (1u << button)) fake_button(c->connection, button, false);
    if (c->canvas_buttons) xcb_flush(c->connection);
    c->canvas_buttons = 0;
    SWELL_WaylandView *view = c->popup_canvas;
    c->popup_canvas = NULL;
    if (view) swell_wayland_view_destroy(view);
  }
  else if (c->popup_canvas)
  {
    canvas_update_input(c);
    swell_wayland_view_invalidate(c->popup_canvas);
  }
}

static bool set_popup_size(Capture *c, Capture::PopupWin &p, int width, int height, int border)
{
  if (p.w == width && p.h == height && p.border == border) return false;
  if (p.pending_pixmap) xcb_free_pixmap(c->connection, p.pending_pixmap);
  p.pending_pixmap = XCB_NONE;
  p.dirty_rect = {-border, -border, width + border, height + border};
  p.pixmap_dirty = !p.damage;
  p.w = width;
  p.h = height;
  p.border = border;
  return true;
}

static void canvas_add_popup(Capture *c, xcb_window_t window, xcb_get_geometry_reply_t *attr, bool xembed)
{
  if (!c) return;
  refresh_native_offset(c);
  int x, y;
  if (!swell_xcb_translate(c->connection, window, swell_xcb_screen(c->connection)->root, 0, 0, &x, &y))
    return;
  x += c->native_x;
  y += c->native_y;
  Capture::PopupWin *popup = NULL;
  for (int popup_idx = 0; popup_idx < c->popups.GetSize(); ++popup_idx)
  {
    Capture::PopupWin &p = *c->popups.Get(popup_idx);
    if (p.x11_win == window)
    {
      popup = &p;
      break;
    }
  }
  if (popup && popup->pixmap.pixmap && popup->x == x && popup->y == y && popup->w == attr->width &&
      popup->h == attr->height && popup->border == attr->border_width)
  {
    canvas_update_input(c);
    if (c->popup_canvas) swell_wayland_view_show(c->popup_canvas, true);
    return;
  }
  if (!popup)
  {
    popup = new Capture::PopupWin;
    c->popups.Add(popup);
    if (wm_connection() && g_damage_event_base >= 0) popup->damage = create_damage(window);
    if (wm_connection() && g_shape_event_base >= 0) xcb_shape_select_input(wm_connection(), window, true);
  }
  popup->x11_win = window;
  popup->xembed = xembed;
  popup->x = x;
  popup->y = y;
  set_popup_size(c, *popup, attr->width, attr->height, attr->border_width);
  update_popup_shape(*popup);
  if (!popup->shape.GetSize())
  {
    canvas_remove_popup(c, window);
    return;
  }
  if (!c->popup_canvas) create_popup_canvas(c);
  if (c->root_popup == XCB_NONE && popup->input.GetSize()) c->root_popup = window;
  canvas_update_input(c);
  if (!c->view)
  {
    dismiss_popups(c);
    return;
  }
  if (c->popup_canvas)
  {
    swell_wayland_view_show(c->popup_canvas, true);
    swell_wayland_view_invalidate(c->popup_canvas);
  }
}

static void modal_request_close(Capture *c, xcb_window_t window)
{
  xcb_client_message_event_t event = {};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.window = window;
  event.type = g_wm->atoms().WM_PROTOCOLS;
  event.format = 32;
  event.data.data32[0] = g_wm->atoms().WM_DELETE_WINDOW;
  event.data.data32[1] = XCB_CURRENT_TIME;
  xcb_send_event(c->connection, false, window, XCB_EVENT_MASK_NO_EVENT, (const char *)&event);
  xcb_flush(c->connection);
}

static void modal_close(SWELL_WaylandView *, void *data)
{
  Capture::ModalWin *m = (Capture::ModalWin *)data;
  if (!has_input_popup(m->cap)) modal_request_close(m->cap, m->x11_win);
}

static bool modal_draw(SWELL_WaylandView *, void *data, cairo_t *cr)
{
  Capture::ModalWin *m = (Capture::ModalWin *)data;
  if (!cr || !m->cap->connection) return false;
  const bool refresh = m->pixmap_dirty;
  if (refresh && m->pixmap.update(m->cap->connection, m->x11_win)) m->pixmap_dirty = false;
  if (!m->pixmap.pixmap) return false;
  cairo_surface_t *surface = read_pixels(m->cap, m->pixmap, m->image, refresh);
  if (!surface) return false;
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_surface(cr, surface, 0, 0);
  cairo_paint(cr);
  cairo_surface_destroy(surface);
  return true;
}

static void modal_motion(Capture::ModalWin *m, int x, int y, unsigned state)
{
  resume_pointer();
  raise_window(m->x11_win);
  int rx = 0, ry = 0;
  swell_xcb_translate(
      wm_connection(), m->x11_win, swell_xcb_screen(m->cap->connection)->root, x, y, &rx, &ry);
  fake_motion(m->cap->connection, rx, ry, state);
}

static bool modal_mouse(SWELL_WaylandView *view, void *data, UINT msg, int x, int y, int wheel, unsigned state)
{
  Capture::ModalWin *m = (Capture::ModalWin *)data;
  if (!m->cap->connection) return false;
  if (msg == SWELL_WAYLAND_MOUSE_LEAVE)
  {
    leave_pointer(m->cap, m->x11_win, state);
    return true;
  }
  bool pressed = false;
  const int button = mouse_button(msg, pressed);
  if (button && pressed) restore_input_focus(m->cap->connection, m->x11_win);
  modal_motion(m, x, y, state);
  if (button)
  {
    fake_button(m->cap->connection, button, pressed);
    if (pressed)
      m->buttons |= 1u << button;
    else
      m->buttons &= ~(1u << button);
    canvas_update_input(m->cap);
  }
  else if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL)
  {
    send_scroll(
        m->cap->connection, msg == WM_MOUSEHWHEEL ? wheel / 120 : 0, msg == WM_MOUSEWHEEL ? -wheel / 120 : 0);
  }
  xcb_flush(m->cap->connection);
  if (msg == SWELL_WAYLAND_MOUSE_ENTER) update_view_cursor(view);
  return true;
}

static Capture::ModalWin *find_modal(xcb_window_t window)
{
  for (const auto &kv : g_captures)
    if (kv.key == kv.val->parent_win)
      for (Capture::ModalWin *m : kv.val->modals)
        if (m->x11_win == window) return m;
  return NULL;
}

bool XWaylandWM::handle_modal_position(const xcb_configure_request_event_t *ev)
{
  Capture::ModalWin *m = find_modal(ev->window);
  if (!m || !m->view || m->fullscreen) return false;
  if (m->buttons == (1u << 1) && (ev->value_mask & (XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y)))
  {
    xcb_get_geometry_reply_t *r =
        xcb_get_geometry_reply(connection_, xcb_get_geometry(connection_, ev->window), NULL);
    const bool move = r && (r->x != ev->x || r->y != ev->y) && r->width == ev->width && r->height == ev->height;
    free(r);
    if (move && swell_wayland_view_begin_move(m->view))
    {
      fake_button(m->cap->connection, 1, false);
      xcb_flush(m->cap->connection);
      m->buttons = 0;
    }
  }
  return true;
}

static bool modal_key(SWELL_WaylandView *, void *data, bool down, uint32_t code, uint32_t sym, unsigned state)
{
  Capture::ModalWin *m = (Capture::ModalWin *)data;
  if (m->cap->root_popup) return capture_key(m->cap, down, code, sym, state);
  forward_key(m->cap->connection, m->x11_win, code, state, down);
  return true;
}

static void modal_focus(SWELL_WaylandView *, void *data, bool active)
{
  if (active) set_active_capture(((Capture::ModalWin *)data)->cap);
}

static void modal_resize(SWELL_WaylandView *, void *data, int width, int height)
{
  Capture::ModalWin *m = (Capture::ModalWin *)data;
  if (m->fullscreen)
  {
    const cairo_rectangle_int_t bounds = capture_monitor(m->cap->connection, m->view);
    if (bounds.width >= width && bounds.height >= height)
    {
      swell_xcb_move_resize(m->cap->connection, m->x11_win, bounds.x, bounds.y, width, height);
      xcb_flush(m->cap->connection);
      return;
    }
  }
  const uint32_t size[] = {(uint32_t)width, (uint32_t)height};
  xcb_configure_window(
      m->cap->connection, m->x11_win, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
  xcb_flush(m->cap->connection);
}

static const SWELL_WaylandViewCallbacks modal_callbacks = {
    modal_draw, modal_mouse, modal_key, modal_close, modal_focus, NULL, modal_resize};

static void modal_update_title(Capture::ModalWin &m)
{
  if (!m.view) return;
  const xcb_atom_t atoms[] = {g_wm->atoms()._NET_WM_NAME, XCB_ATOM_WM_NAME};
  for (xcb_atom_t atom : atoms)
  {
    xcb_get_property_reply_t *reply = xcb_get_property_reply(m.cap->connection,
        xcb_get_property(m.cap->connection, false, m.x11_win, atom, XCB_ATOM_ANY, 0, 1024), NULL);
    if (reply && reply->format == 8 && reply->type != XCB_ATOM_NONE)
    {
      const char *value = (const char *)xcb_get_property_value(reply);
      const int length = xcb_get_property_value_length(reply);
      char *title = reply->type == XCB_ATOM_STRING
                        ? g_convert(value, length, "UTF-8", "ISO-8859-1", NULL, NULL, NULL)
                        : g_utf8_make_valid(value, length);
      swell_wayland_view_set_title(m.view, title);
      g_free(title);
      free(reply);
      return;
    }
    free(reply);
  }
  swell_wayland_view_set_title(m.view, "");
}

static void modal_update_size_limits(Capture::ModalWin &m)
{
  if (!m.view || m.fullscreen) return;
  xcb_size_hints_t hints = {};
  xcb_icccm_get_wm_normal_hints_reply(
      m.cap->connection, xcb_icccm_get_wm_normal_hints(m.cap->connection, m.x11_win), &hints, NULL);
  int min_width = 0, min_height = 0, max_width = 0, max_height = 0;
  if (hints.flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE)
  {
    min_width = max(0, hints.min_width);
    min_height = max(0, hints.min_height);
  }
  if (hints.flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE)
  {
    max_width = max(min_width, hints.max_width);
    max_height = max(min_height, hints.max_height);
  }
  swell_wayland_view_set_size_limits(m.view, min_width, min_height, max_width, max_height);
}

static void modal_create_view(Capture::ModalWin &m, int width, int height)
{
  RECT r = {0, 0, width, height};
  m.view =
      swell_wayland_view_create(m.cap->hwnd, m.cap->view, &r, SWELL_WAYLAND_TOPLEVEL, &modal_callbacks, &m);
  if (m.view)
  {
    if (m.fullscreen)
      swell_wayland_view_fullscreen(m.view);
    else
      swell_wayland_view_set_decorated(m.view, g_wm->window_decorated(m.x11_win));
    modal_update_size_limits(m);
    modal_update_title(m);
    swell_wayland_view_show(m.view, true);
    swell_wayland_view_focus(m.view);
  }
}

static void create_modal(Capture *c, xcb_window_t window, int width, int height, bool fullscreen)
{
  for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
  {
    Capture::ModalWin &m = *c->modals.Get(modal_idx);
    if (m.x11_win == window) return;
  }
  Capture::ModalWin &m = *c->modals.Add(new Capture::ModalWin);
  m.cap = c;
  m.x11_win = window;
  m.fullscreen = fullscreen;
  if (wm_connection() && g_damage_event_base >= 0) m.damage = create_damage(window);
  if (c->view || !c->hwnd) modal_create_view(m, width, height);
}

static void modal_remove(Capture *c, xcb_window_t window)
{
  for (int i = 0; i < c->modals.GetSize(); ++i)
  {
    Capture::ModalWin *modal = c->modals.Get(i);
    if (modal->x11_win != window) continue;
    for (int button = 1; button < 32; ++button)
      if (modal->buttons & (1u << button)) fake_button(c->connection, button, false);
    if (modal->buttons) xcb_flush(c->connection);
    if (i == c->modals.GetSize() - 1)
      while (c->popups.GetSize()) canvas_remove_popup(c, c->popups.GetLast()->x11_win);
    if (modal->damage && wm_connection()) xcb_damage_destroy(wm_connection(), modal->damage);
    if (modal->view == c->view) c->view = NULL;
    if (modal->view) swell_wayland_view_destroy(modal->view);
    c->modals.Delete(i, true);
    break;
  }
}

static bool covers_monitor(xcb_connection_t *connection, int x, int y, int width, int height)
{
  xcb_randr_get_monitors_reply_t *reply = xcb_randr_get_monitors_reply(
      connection, xcb_randr_get_monitors(connection, swell_xcb_screen(connection)->root, true), NULL);
  if (!reply) return false;
  bool match = false;
  for (xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(reply); it.rem;
      xcb_randr_monitor_info_next(&it))
    if (it.data->x == x && it.data->y == y && it.data->width == width && it.data->height == height)
    {
      match = true;
      break;
    }
  free(reply);
  return match;
}

static void handle_new_window(
    xcb_window_t win, Capture *state, xcb_get_geometry_reply_t *attr, bool override_redirect)
{
  if (!state || !state->connection || !win) return;
  auto bridge = g_bridges.Get(state->hwnd);
  if (bridge != NULL && bridge->external_gl) return;

  for (int popup_idx = 0; popup_idx < state->popups.GetSize(); ++popup_idx)
  {
    Capture::PopupWin &p = *state->popups.Get(popup_idx);
    if (p.x11_win == win)
    {
      canvas_add_popup(state, win, attr, p.xembed);
      return;
    }
  }
  for (int modal_idx = 0; modal_idx < state->modals.GetSize(); ++modal_idx)
  {
    Capture::ModalWin &m = *state->modals.Get(modal_idx);
    if (m.x11_win == win) return;
  }

  const XWaylandWM::WindowType type = g_wm->window_type(win, override_redirect);
  if (type == XWaylandWM::DRAG_ICON)
  {
    DEBUG_PRINT(
        "[DNDCOORD] ignoring XDND icon window 0x%lx (not compositing as popup)\n", (unsigned long)win);
    return;
  }

  const bool xembed = type == XWaylandWM::XEMBED_POPUP;
  const bool fullscreen =
      xembed && covers_monitor(state->connection, attr->x, attr->y, attr->width, attr->height);
  if (type == XWaylandWM::NORMAL || fullscreen)
    create_modal(state, win, attr->width, attr->height, fullscreen);
  else
  {
    if (override_redirect) swell_xcb_raise(wm_connection(), win);
    canvas_add_popup(state, win, attr, xembed);
  }
}

static void place_container(XWaylandBridge *bridge, int width, int height, bool update_monitor = false)
{
  xcb_atom_t monitor = update_monitor ? XCB_NONE : bridge->monitor;
  const cairo_rectangle_int_t bounds = capture_monitor(bridge->connection, bridge->view, &monitor);
  if (update_monitor && monitor == bridge->monitor &&
      !memcmp(&bounds, &bridge->monitor_bounds, sizeof(bounds))) return;
  bridge->monitor = monitor;
  bridge->monitor_bounds = bounds;
  swell_xcb_move_resize(wm_connection(), bridge->parent, bounds.x + wdl_max((bounds.width - width) / 2, 0),
      bounds.y + wdl_max((bounds.height - height) / 2, 0), width, height);
  xcb_flush(wm_connection());
}

void xw_bridge_update_monitor(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge || !bridge->view || !bridge->has_last_size_pos) return;
  Capture *c = bridge->cap;
  if (c)
  {
    c->monitor_pending = c->popups.GetSize() || c->modals.GetSize() || capture_buttons(c);
    if (c->monitor_pending) return;
  }
  const RECT &r = bridge->last_size_pos;
  place_container(bridge, wdl_max(r.right - r.left, 1), wdl_max(r.bottom - r.top, 1), true);
}

static bool try_create_plugin(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge || bridge->native || bridge->external_gl) return true;
  if (!bridge->placed)
  {
    xw_size(hwnd);
    if (g_bridges.Get(hwnd) != bridge) return true;
  }
  if (!bridge->cap && bridge->connection && bridge->parent)
  {
    const xcb_window_t plugin = first_child(bridge->connection, bridge->parent);
    if (plugin)
    {
      Capture *c = setup_capture(bridge->connection, bridge->parent, plugin, hwnd);
      if (!c) return false;
      c->view = bridge->view;
      c->source_x = bridge->source_x;
      c->source_y = bridge->source_y;
      bridge->cap = c;
      update_gui_window(c);
      if (c->view)
      {
        swell_wayland_view_reset_gl(c->view);
        swell_wayland_view_invalidate(c->view);
      }
    }
  }
  if (bridge->placed && bridge->cap) KillTimer(hwnd, 1);
  return true;
}

static bool window_shape_empty(xcb_connection_t *connection, xcb_window_t window)
{
  xcb_shape_query_extents_reply_t *shape = xcb_shape_query_extents_reply(
      connection, xcb_shape_query_extents(connection, window), NULL);
  const bool empty = shape && shape->bounding_shaped &&
      (!shape->bounding_shape_extents_width || !shape->bounding_shape_extents_height);
  free(shape);
  return empty;
}

static Capture *find_window_owner(xcb_window_t window, bool &known_owner)
{
  xcb_connection_t *connection = wm_connection();
  const xcb_window_t root = swell_xcb_screen(connection)->root;
  xcb_window_t owner = XCB_NONE;
  for (unsigned int depth = 0; window && window != root && depth < 64; ++depth)
  {
    if (Capture *c = find_capture(window)) return c;
    for (const auto &kv : g_bridges)
      if (kv.val->parent == window)
      {
        known_owner = true;
        try_create_plugin(kv.key);
        return find_capture(window);
      }
    for (const auto &kv : g_captures)
    {
      Capture *c = kv.val;
      if (kv.key != c->parent_win) continue;
      for (int popup_idx = 0; popup_idx < c->popups.GetSize(); ++popup_idx)
      {
        const Capture::PopupWin &p = *c->popups.Get(popup_idx);
        if (p.x11_win == window) return c;
      }
      for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
      {
        const Capture::ModalWin &m = *c->modals.Get(modal_idx);
        if (m.x11_win == window) return c;
      }
    }
    const auto transient = xcb_icccm_get_wm_transient_for(connection, window);
    if (window == owner && !known_owner)
    {
      const auto attributes = xcb_get_window_attributes(connection, window);
      const bool empty = window_shape_empty(connection, window);
      xcb_get_window_attributes_reply_t *attr = xcb_get_window_attributes_reply(connection, attributes, NULL);
      known_owner = attr && attr->map_state == XCB_MAP_STATE_VIEWABLE && !empty;
      free(attr);
    }
    owner = XCB_NONE;
    xcb_icccm_get_wm_transient_for_reply(connection, transient, &owner, NULL);
    if (owner)
    {
      window = owner;
      continue;
    }
    xcb_query_tree_reply_t *tree =
        xcb_query_tree_reply(connection, xcb_query_tree(connection, window), NULL);
    window = tree ? tree->parent : XCB_NONE;
    free(tree);
  }
  return NULL;
}

static void on_popup_mapped(xcb_window_t w)
{
  const xcb_setup_t *setup = xcb_get_setup(wm_connection());
  if ((w & ~setup->resource_id_mask) == setup->resource_id_base) return;
  for (const auto &kv : g_bridges)
    if (kv.val->parent == w) return;
  xcb_get_window_attributes_cookie_t attributes_request = xcb_get_window_attributes(wm_connection(), w);
  xcb_get_geometry_cookie_t geometry_request = xcb_get_geometry(wm_connection(), w);
  xcb_query_tree_cookie_t tree_request = xcb_query_tree(wm_connection(), w);
  xcb_get_window_attributes_reply_t *attributes =
      xcb_get_window_attributes_reply(wm_connection(), attributes_request, NULL);
  xcb_get_geometry_reply_t *geometry = xcb_get_geometry_reply(wm_connection(), geometry_request, NULL);
  xcb_query_tree_reply_t *tree = xcb_query_tree_reply(wm_connection(), tree_request, NULL);
  const bool top_level = tree && tree->parent == swell_xcb_screen(wm_connection())->root;
  free(tree);
  if (!attributes || attributes->map_state != XCB_MAP_STATE_VIEWABLE ||
      attributes->_class != XCB_WINDOW_CLASS_INPUT_OUTPUT || !geometry || !top_level)
  {
    free(attributes);
    free(geometry);
    return;
  }
  const bool override_redirect = attributes->override_redirect;
  xcb_get_geometry_reply_t attr = *geometry;
  free(attributes);
  free(geometry);

  bool known_owner = false;
  if (Capture *owner = find_window_owner(w, known_owner))
  {
    handle_new_window(w, owner, &attr, override_redirect);
    return;
  }

  if (known_owner) return;

  const bool toplevel = !override_redirect && g_wm->can_close(w) &&
      g_wm->window_type(w, false) == XWaylandWM::NORMAL;
  if (g_active_capture && (g_active_capture->hwnd || !toplevel) &&
      g_wm->owns_window(w, g_active_capture->gui_win))
  {
    handle_new_window(w, g_active_capture, &attr, override_redirect);
    return;
  }

  for (auto &kv : g_captures)
  {
    Capture *cand = kv.val;
    if (kv.key != cand->parent_win || (!cand->hwnd && toplevel) || cand == g_active_capture) continue;
    if (g_wm->owns_window(w, cand->gui_win))
    {
      handle_new_window(w, cand, &attr, override_redirect);
      return;
    }
  }

  if (g_active_capture && g_active_capture->hwnd && g_wm->owns_window(w, g_active_capture->gui_win, true))
    handle_new_window(w, g_active_capture, &attr, override_redirect);
  else if (toplevel && !window_shape_empty(wm_connection(), w))
  {
    Capture *c = new Capture;
    c->connection = wm_connection();
    c->parent_win = c->gui_win = w;
    g_captures.Insert(w, c);
    create_modal(c, w, attr.width, attr.height, false);
    c->view = c->modals.Get(0)->view;
    if (!c->view) cleanup_capture(c);
  }
}

static void on_popup_unmapped(xcb_window_t w)
{
  Capture *standalone = find_capture(w);
  if (standalone && !standalone->hwnd)
  {
    cleanup_capture(standalone);
    return;
  }
  for (auto &kv : g_captures)
  {
    Capture *c = kv.val;
    if (!c || kv.key != c->parent_win) continue;
    for (int popup_idx = 0; popup_idx < c->popups.GetSize(); ++popup_idx)
    {
      const Capture::PopupWin &popup = *c->popups.Get(popup_idx);
      if (popup.x11_win == w)
      {
        canvas_remove_popup(c, w);
        return;
      }
    }
    for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
    {
      const Capture::ModalWin &modal = *c->modals.Get(modal_idx);
      if (modal.x11_win == w)
      {
        modal_remove(c, w);
        return;
      }
    }
  }
}

static bool update_fullscreen(Capture *c, xcb_window_t window, int width, int height, bool was_fullscreen)
{
  xcb_get_geometry_reply_t *attr =
      xcb_get_geometry_reply(c->connection, xcb_get_geometry(c->connection, window), NULL);
  if (!attr) return false;
  const bool changed = attr->width == width && attr->height == height &&
      covers_monitor(c->connection, attr->x, attr->y, width, height) != was_fullscreen;
  if (changed)
  {
    if (was_fullscreen)
    {
      modal_remove(c, window);
      canvas_add_popup(c, window, attr, true);
    }
    else
    {
      canvas_remove_popup(c, window);
      create_modal(c, window, width, height, true);
    }
  }
  free(attr);
  return changed;
}

static void name_popup_pixmap(Capture *c, Capture::PopupWin &p)
{
  if (p.pending_pixmap) return;
  p.pending_rect = p.dirty_rect;
  p.dirty_rect = {};
  p.pending_pixmap = name_window_pixmap(c->connection, p.x11_win);
  xcb_client_message_event_t event = {};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.format = 32;
  event.window = p.x11_win;
  event.type = g_wm->atoms()._REAPERX_POPUP_PIXMAP;
  event.data.data32[0] = c->parent_win;
  event.data.data32[1] = p.pending_pixmap;
  xcb_send_event(c->connection, false, g_wm->host_focus_window(), XCB_EVENT_MASK_NO_EVENT, (const char *)&event);
  p.pending_geometry = pixmap_geometry(c->connection, p.pending_pixmap);
}

static void popup_pixmap_named(const xcb_client_message_event_t *event)
{
  if (event->format != 32) return;
  Capture *c = find_capture(event->data.data32[0]);
  if (!c || c->parent_win != event->data.data32[0]) return;
  for (int i = 0; i < c->popups.GetSize(); ++i)
  {
    Capture::PopupWin &p = *c->popups.Get(i);
    if (p.x11_win != event->window || !p.pending_pixmap || p.pending_pixmap != event->data.data32[1]) continue;
    const bool more_damage = p.dirty_rect.right > p.dirty_rect.left;
    if (p.pixmap.update(c->connection, p.x11_win, p.pending_pixmap, &p.pending_geometry))
    {
      p.pixmap_dirty = true;
      invalidate_popup(c, p, &p.pending_rect);
    }
    else UnionRect(&p.dirty_rect, &p.dirty_rect, &p.pending_rect);
    p.pending_pixmap = XCB_NONE;
    if (more_damage) name_popup_pixmap(c, p);
    return;
  }
}

static void on_window_configured(const xcb_configure_notify_event_t *event)
{
  const xcb_window_t window = event->window;
  const int width = event->width, height = event->height;
  for (const auto &kv : g_captures)
  {
    Capture *c = kv.val;
    if (kv.key != c->parent_win) continue;
    for (int popup_idx = 0; popup_idx < c->popups.GetSize(); ++popup_idx)
    {
      Capture::PopupWin &p = *c->popups.Get(popup_idx);
      if (p.x11_win != window) continue;
      if (p.xembed && update_fullscreen(c, window, width, height, false)) return;
      int x, y;
      if (!swell_xcb_translate(c->connection, window, swell_xcb_screen(c->connection)->root, 0, 0, &x, &y))
        return;
      refresh_native_offset(c);
      invalidate_popup(c, p);
      p.x = x + c->native_x;
      p.y = y + c->native_y;
      if (set_popup_size(c, p, width, height, event->border_width)) update_popup_shape(p);
      canvas_update_input(c);
      invalidate_popup(c, p);
      return;
    }
    for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
    {
      Capture::ModalWin &m = *c->modals.Get(modal_idx);
      if (m.x11_win != window) continue;
      RECT r = {};
      if (m.view) swell_wayland_view_rect(m.view, &r);
      const bool resized = !m.view || r.right - r.left != width || r.bottom - r.top != height;
      if (m.view && m.fullscreen && resized && update_fullscreen(c, window, width, height, true)) return;
      if (resized || m.pixmap.width != width || m.pixmap.height != height)
      {
        m.pixmap_dirty = true;
        r.right = r.left + width;
        r.bottom = r.top + height;
        if (m.view)
        {
          if (resized && !m.fullscreen)
          {
            swell_wayland_view_move(m.view, &r);
            canvas_update_input(c);
          }
          swell_wayland_view_invalidate(m.view);
        }
      }
      return;
    }
  }
}

static void handle_damage_notify(xcb_damage_notify_event_t *event)
{
  Capture *editor = find_capture(event->drawable);
  if (editor && editor->hwnd && editor->damage == event->damage)
  {
    xcb_damage_subtract(editor->connection, event->damage, XCB_NONE, XCB_NONE);
    editor->pixmap_dirty = true;
    if (editor->view)
    {
      if (editor->pixmap.width != event->geometry.width || editor->pixmap.height != event->geometry.height)
        swell_wayland_view_invalidate(editor->view);
      else
        invalidate_view(editor->view, event->area.x - editor->source_x, event->area.y - editor->source_y, event->area.width,
            event->area.height);
    }
    return;
  }
  for (const auto &kv : g_captures)
  {
    Capture *c = kv.val;
    if (kv.key != c->parent_win) continue;
    for (int popup_idx = 0; popup_idx < c->popups.GetSize(); ++popup_idx)
    {
      Capture::PopupWin &p = *c->popups.Get(popup_idx);
      if (p.x11_win == event->drawable && p.damage == event->damage)
      {
        xcb_damage_subtract(c->connection, event->damage, XCB_NONE, XCB_NONE);
        const xcb_rectangle_t &a = event->area;
        const RECT r = {a.x, a.y, a.x + a.width, a.y + a.height};
        UnionRect(&p.dirty_rect, &p.dirty_rect, &r);
        name_popup_pixmap(c, p);
        return;
      }
    }
    for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
    {
      Capture::ModalWin &m = *c->modals.Get(modal_idx);
      if (m.x11_win == event->drawable && m.damage == event->damage)
      {
        xcb_damage_subtract(c->connection, event->damage, XCB_NONE, XCB_NONE);
        m.pixmap_dirty = true;
        invalidate_view(m.view, event->area.x, event->area.y, event->area.width, event->area.height);
        return;
      }
    }
  }
}

static void handle_xdnd_from_plugin(xcb_client_message_event_t *event)
{
  const WMAtoms &atoms = g_wm->atoms();
  xcb_client_message_event_t reply = {};
  reply.response_type = XCB_CLIENT_MESSAGE;
  reply.window = event->data.data32[0];
  if (!reply.window) return;
  if (event->type == atoms.XdndPosition)
    reply.type = atoms.XdndStatus;
  else if (event->type == atoms.XdndDrop)
    reply.type = atoms.XdndFinished;
  else
    return;
  reply.format = 32;
  reply.data.data32[0] = event->window;
  xcb_send_event(wm_connection(), false, reply.window, XCB_EVENT_MASK_NO_EVENT, (const char *)&reply);
  xcb_flush(wm_connection());
}

static void bridge_handle_event(xcb_generic_event_t *ev, xcb_window_t container)
{
  const uint8_t type = ev->response_type & 0x7f;
  if (!container && type == g_randr_event)
  {
    for (const auto &item : g_bridges) xw_bridge_update_monitor(item.key);
    return;
  }
  if (container && !(ev->response_type & 0x80) && (type == XCB_MOTION_NOTIFY || type == XCB_BUTTON_RELEASE))
  {
    auto *button = (xcb_button_release_event_t *)ev;
    Capture *c = find_capture(container);
    if (!c || !c->plugin_win || button->event != button->root ||
        (type == XCB_BUTTON_RELEASE && (button->detail < 1 || button->detail > 3))) return;
    if (!c->press_window)
    {
      for (xcb_window_t child = c->plugin_win; child;
          child = child_at(c->connection, c->plugin_win, child, c->press_position))
        c->press_window = child;
    }
    int x, y;
    if (!swell_xcb_translate(c->connection, button->root, c->press_window, button->root_x, button->root_y, &x, &y))
      return;
    button->event = c->press_window;
    button->child = XCB_NONE;
    button->event_x = x;
    button->event_y = y;
    const uint32_t mask = type == XCB_BUTTON_RELEASE ? XCB_EVENT_MASK_BUTTON_RELEASE :
        XCB_EVENT_MASK_POINTER_MOTION | XCB_EVENT_MASK_BUTTON_MOTION |
        (button->state & (XCB_BUTTON_MASK_1 | XCB_BUTTON_MASK_2 | XCB_BUTTON_MASK_3));
    xcb_send_event(c->connection, true, c->press_window, mask, (const char *)button);
    POINT point;
    if (type == XCB_BUTTON_RELEASE && !c->view_buttons && swell_wayland_view_has_pointer(c->view, &point))
      forward_motion(c, point.x + c->source_x, point.y + c->source_y, -1);
    return;
  }
  if ((ev->response_type & 0x80) && (type == XCB_KEY_PRESS || type == XCB_KEY_RELEASE))
  {
    const xcb_key_press_event_t *key = (xcb_key_press_event_t *)ev;
    for (const auto &item : g_bridges)
      if (item.val->parent == key->event)
      {
        swell_wayland_view_return_key(item.val->view, key->detail, key->state, type == XCB_KEY_PRESS);
        return;
      }
  }
  xcb_window_t dnd_catcher = g_wm ? g_wm->dnd_catcher_window() : 0;
  if (dnd_catcher &&
      ((type == XCB_MAP_NOTIFY && ((xcb_map_notify_event_t *)ev)->window == dnd_catcher) ||
          (type == XCB_UNMAP_NOTIFY && ((xcb_unmap_notify_event_t *)ev)->window == dnd_catcher) ||
          (type == XCB_CLIENT_MESSAGE && ((xcb_client_message_event_t *)ev)->window == dnd_catcher)))
    return;

  if (g_cursor_event_base >= 0 && type == g_cursor_event_base + XCB_XFIXES_CURSOR_NOTIFY)
  {
    for (const auto &item : g_bridges) update_view_cursor(item.val->view);
    for (const auto &item : g_captures)
    {
      Capture *c = item.val;
      if (item.key != c->parent_win) continue;
      update_canvas_cursor(c, true);
      for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
      {
        const Capture::ModalWin &modal = *c->modals.Get(modal_idx);
        update_view_cursor(modal.view);
      }
    }
    return;
  }

  if (g_damage_event_base >= 0 && type == g_damage_event_base + XCB_DAMAGE_NOTIFY)
  {
    handle_damage_notify((xcb_damage_notify_event_t *)ev);
    return;
  }

  if (g_shape_event_base >= 0 && type == g_shape_event_base + XCB_SHAPE_NOTIFY)
  {
    xcb_shape_notify_event_t *shape = (xcb_shape_notify_event_t *)ev;
    if (shape->shape_kind != XCB_SHAPE_SK_BOUNDING && shape->shape_kind != XCB_SHAPE_SK_INPUT) return;
    for (auto &kv : g_captures)
    {
      Capture *c = kv.val;
      if (kv.key != c->parent_win) continue;
      for (int popup_idx = 0; popup_idx < c->popups.GetSize(); ++popup_idx)
      {
        Capture::PopupWin &p = *c->popups.Get(popup_idx);
        if (p.x11_win != shape->affected_window) continue;
        update_popup_shape(p);
        if (!p.shape.GetSize())
        {
          canvas_remove_popup(c, p.x11_win);
          return;
        }
        if (!c->popup_canvas)
        {
          create_popup_canvas(c);
          if (c->popup_canvas) swell_wayland_view_show(c->popup_canvas, true);
        }
        canvas_update_input(c);
        if (shape->shape_kind == XCB_SHAPE_SK_BOUNDING) invalidate_popup(c, p);
        return;
      }
    }
    if (shape->shape_kind == XCB_SHAPE_SK_BOUNDING) on_popup_mapped(shape->affected_window);
    return;
  }

  if (type == XCB_PROPERTY_NOTIFY)
  {
    xcb_property_notify_event_t *property = (xcb_property_notify_event_t *)ev;
    if (property->atom == g_wm->atoms()._XEMBED_INFO)
    {
      Capture *c = find_capture(property->window);
      if (c && c->plugin_win == property->window) update_xembed(c);
      return;
    }
    if (property->atom == XCB_ATOM_WM_NAME || property->atom == g_wm->atoms()._NET_WM_NAME ||
        property->atom == XCB_ATOM_WM_NORMAL_HINTS || property->atom == g_wm->atoms().motif_hints)
    {
      Capture::ModalWin *m = find_modal(property->window);
      if (!m) return;
      if (property->atom == g_wm->atoms().motif_hints)
        swell_wayland_view_set_decorated(m->view, g_wm->window_decorated(m->x11_win));
      else if (property->atom == XCB_ATOM_WM_NORMAL_HINTS)
        modal_update_size_limits(*m);
      else
        modal_update_title(*m);
    }
    return;
  }

  if (type == XCB_CLIENT_MESSAGE)
  {
    xcb_client_message_event_t *message = (xcb_client_message_event_t *)ev;
    if (message->type == g_wm->atoms()._REAPERX_POPUP_PIXMAP)
      popup_pixmap_named(message);
    else
      handle_xdnd_from_plugin(message);
    return;
  }

  if (type == XCB_DESTROY_NOTIFY || type == XCB_REPARENT_NOTIFY)
  {
    const xcb_window_t window = ((xcb_destroy_notify_event_t *)ev)->window;
    for (auto &kv : g_captures)
    {
      Capture *c = kv.val;
      if (kv.key != c->parent_win || c->plugin_win != window ||
          (int32_t)(ev->full_sequence - c->sequence) < 0)
        continue;
      if (type == XCB_REPARENT_NOTIFY)
      {
        if (((xcb_reparent_notify_event_t *)ev)->parent == c->parent_win) continue;
        xcb_xfixes_change_save_set(c->connection, XCB_SET_MODE_DELETE, XCB_XFIXES_SAVE_SET_TARGET_ROOT,
            XCB_XFIXES_SAVE_SET_MAPPING_UNMAP, window);
        xcb_flush(c->connection);
      }
      HWND hwnd = c->hwnd;
      XWaylandBridge *bridge = (XWaylandBridge *)hwnd->m_private_data;
      swell_wayland_view_reset_gl(c->view);
      bridge->cap = NULL;
      cleanup_capture(c);
      if (bridge->view) swell_wayland_view_invalidate(bridge->view);
      if (!bridge->external_gl) SetTimer(hwnd, 1, 100, NULL);
      return;
    }
  }
  if (type == XCB_MAP_NOTIFY || type == XCB_DESTROY_NOTIFY || type == XCB_REPARENT_NOTIFY)
  {
    const xcb_window_t parent = ((xcb_map_notify_event_t *)ev)->event;
    Capture *c = find_capture(parent);
    if (c && c->plugin_win == parent)
    {
      update_gui_window(c);
      return;
    }
  }

  if (type != XCB_MAP_NOTIFY && type != XCB_UNMAP_NOTIFY && type != XCB_CONFIGURE_NOTIFY) return;
  Capture *c = find_capture(((xcb_map_notify_event_t *)ev)->window);
  if (c && c->hwnd) return;
  switch (type)
  {
    case XCB_MAP_NOTIFY:
      on_popup_mapped(((xcb_map_notify_event_t *)ev)->window);
      break;
    case XCB_UNMAP_NOTIFY:
      on_popup_unmapped(((xcb_unmap_notify_event_t *)ev)->window);
      break;
    case XCB_CONFIGURE_NOTIFY:
      on_window_configured((xcb_configure_notify_event_t *)ev);
      break;
    default:
      break;
  }
}

static void dismiss_popups(Capture *c)
{
  if (!c || !c->connection || !c->popups.GetSize()) return;
  park_pointer(0, 0);
  if (c->root_popup)
  {
    int levels = 0;
    for (int popup_idx = 0; popup_idx < c->popups.GetSize(); ++popup_idx)
    {
      const Capture::PopupWin &p = *c->popups.Get(popup_idx);
      if (p.input.GetSize()) ++levels;
    }
    xcb_key_symbols_t *symbols = xcb_key_symbols_alloc(c->connection);
    xcb_keycode_t *codes = symbols ? xcb_key_symbols_get_keycode(symbols, XKB_KEY_Escape) : NULL;
    const int keycode = codes ? codes[0] : 0;
    free(codes);
    if (symbols) xcb_key_symbols_free(symbols);
    if (keycode)
      for (int i = 0; i < wdl_max(levels, 1); ++i)
      {
        forward_key(c->connection, c->root_popup, keycode, 0, true);
        forward_key(c->connection, c->root_popup, keycode, 0, false);
      }
    xcb_set_input_focus(
        c->connection, XCB_INPUT_FOCUS_POINTER_ROOT, swell_xcb_screen(c->connection)->root, XCB_CURRENT_TIME);
    xcb_flush(c->connection);
  }
}

bool xw_bridge_dismiss_popups()
{
  bool any = false;
  for (auto &kv : g_captures)
  {
    Capture *c = kv.val;
    if (!c || kv.key != c->parent_win) continue;
    if (has_input_popup(c))
    {
      dismiss_popups(c);
      any = true;
    }
  }
  return any;
}

static bool capture_owned_by(const Capture *c, HWND hwnd)
{
  HWND owner = c->hwnd;
  while (owner && owner != hwnd) owner = owner->m_parent ? owner->m_parent : owner->m_owner;
  return owner != NULL;
}

bool xw_bridge_popup_blocks_close(HWND hwnd)
{
  for (auto &kv : g_captures)
  {
    Capture *c = kv.val;
    if (kv.key != c->parent_win) continue;
    if (capture_owned_by(c, hwnd) && has_input_popup(c)) return true;
  }
  return false;
}

bool xw_bridge_close_owned(HWND hwnd)
{
  bool any = false;
  for (auto &kv : g_captures)
  {
    Capture *c = kv.val;
    if (!c || kv.key != c->parent_win) continue;
    if (!capture_owned_by(c, hwnd)) continue;
    if (c->popups.GetSize())
    {
      any = true;
      dismiss_popups(c);
      while (c->popups.GetSize()) canvas_remove_popup(c, c->popups.GetLast()->x11_win);
    }
    if (c->modals.GetSize() && c->connection)
    {
      for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
      {
        Capture::ModalWin &md = *c->modals.Get(modal_idx);
        if (!md.x11_win) continue;
        any = true;
        modal_request_close(c, md.x11_win);
      }
      xcb_flush(c->connection);
    }
  }
  return any;
}

static xcb_window_t warp_destination(xcb_record_enable_context_reply_t *record, xcb_window_t root, POINT &point)
{
  const uint32_t *data = (const uint32_t *)(record + 1);
  for (uint32_t left = record->length; !record->client_swapped && left;)
  {
    const auto *core = (const xcb_warp_pointer_request_t *)data;
    const unsigned size = core->length;
    if (!size || size > left) break;
    left -= size;
    data += size;
    if (left) continue;
    if (core->major_opcode == XCB_WARP_POINTER && size == sizeof(*core) / 4)
    {
      if (core->src_window && (core->src_window != root || core->src_x > 0 || core->src_y > 0 ||
                               core->src_width || core->src_height)) break;
      point = {core->dst_x, core->dst_y};
      return core->dst_window;
    }
    const auto *xi = (const xcb_input_xi_warp_pointer_request_t *)core;
    if (xi->minor_opcode == XCB_INPUT_XI_WARP_POINTER && size == sizeof(*xi) / 4)
    {
      if (xi->src_win && (xi->src_win != root || xi->src_x > 0 || xi->src_y > 0 ||
                          xi->src_width || xi->src_height)) break;
      point = {xi->dst_x / 65536, xi->dst_y / 65536};
      return xi->dst_win;
    }
  }
  return XCB_NONE;
}

static void forward_pointer_warp(xcb_window_t dest, POINT target)
{
  xcb_connection_t *connection = wm_connection();
  for (const auto &kv : g_captures)
  {
    Capture *c = kv.val;
    if (kv.key != c->parent_win || !c->plugin_win || !swell_wayland_view_has_pointer(c->view)) continue;
    if (dest)
    {
      if (!swell_xcb_translate(connection, dest, c->plugin_win, target.x, target.y, &target.x, &target.y))
        return;
    }
    else
    {
      xcb_query_pointer_reply_t *p =
          xcb_query_pointer_reply(connection, xcb_query_pointer(connection, c->plugin_win), NULL);
      if (!p) return;
      target = {p->win_x, p->win_y};
      free(p);
    }
    swell_wayland_view_warp_pointer(c->view, target.x - c->source_x, target.y - c->source_y);
    return;
  }
}

struct PointerWarpMonitor
{
  xcb_connection_t *connection;
  unsigned int sequence;
};

static gboolean pointer_warp_ready(gint, GIOCondition condition, gpointer data)
{
  PointerWarpMonitor *monitor = (PointerWarpMonitor *)data;
  if (condition & (G_IO_HUP | G_IO_ERR)) return G_SOURCE_REMOVE;
  bool warped = false;
  xcb_window_t dest = XCB_NONE;
  POINT target = {};
  void *reply;
  while (xcb_poll_for_reply(monitor->connection, monitor->sequence, &reply, NULL))
  {
    auto *r = (xcb_record_enable_context_reply_t *)reply;
    if (!r) return G_SOURCE_REMOVE;
    const int category = r->category;
    if (category == XRecordFromClient)
    {
      dest = warp_destination(r, swell_xcb_screen(monitor->connection)->root, target);
      warped = true;
    }
    free(r);
    if (category == XRecordEndOfData) return G_SOURCE_REMOVE;
  }
  if (warped) forward_pointer_warp(dest, target);
  return xcb_connection_has_error(monitor->connection) ? G_SOURCE_REMOVE : G_SOURCE_CONTINUE;
}

static void free_pointer_warp_monitor(gpointer data)
{
  PointerWarpMonitor *monitor = (PointerWarpMonitor *)data;
  xcb_disconnect(monitor->connection);
  delete monitor;
}

static void watch_pointer_warps()
{
  xcb_connection_t *connection = xcb_connect(XWaylandWM::display_name(), NULL);
  const xcb_query_extension_reply_t *record = xcb_get_extension_data(connection, &xcb_record_id);
  if (!record || !record->present)
  {
    xcb_disconnect(connection);
    return;
  }
  xcb_record_range_t range = {};
  range.core_requests = {XCB_WARP_POINTER, XCB_WARP_POINTER};
  const xcb_query_extension_reply_t *xi = xcb_get_extension_data(connection, &xcb_input_id);
  if (xi && xi->present)
  {
    range.ext_requests.major = {xi->major_opcode, xi->major_opcode};
    range.ext_requests.minor = {XCB_INPUT_XI_WARP_POINTER, XCB_INPUT_XI_WARP_POINTER};
  }
  const xcb_record_client_spec_t clients = XCB_RECORD_CS_ALL_CLIENTS;
  const xcb_record_context_t context = xcb_generate_id(connection);
  xcb_record_create_context(connection, context, 0, 1, 1, &clients, &range);
  const auto cookie = xcb_record_enable_context(connection, context);
  if (xcb_flush(connection) <= 0)
  {
    xcb_disconnect(connection);
    return;
  }
  g_unix_fd_add_full(G_PRIORITY_DEFAULT, xcb_get_file_descriptor(connection),
      (GIOCondition)(G_IO_IN | G_IO_ERR | G_IO_HUP), pointer_warp_ready,
      new PointerWarpMonitor{connection, cookie.sequence}, free_pointer_warp_monitor);
}

void init_private_xwayland()
{
  if (!XWaylandWM::init_bridge_wm()) return;

  if (swell_wayland_can_warp_pointer()) watch_pointer_warps();

  const xcb_query_extension_reply_t *damage = xcb_get_extension_data(wm_connection(), &xcb_damage_id);
  if (damage && damage->present)
  {
    free(xcb_damage_query_version_reply(
        wm_connection(), xcb_damage_query_version(wm_connection(), 1, 1), NULL));
    g_damage_event_base = damage->first_event;
  }
  const xcb_query_extension_reply_t *shape = xcb_get_extension_data(wm_connection(), &xcb_shape_id);
  if (shape && shape->present)
  {
    free(xcb_shape_query_version_reply(wm_connection(), xcb_shape_query_version(wm_connection()), NULL));
    g_shape_event_base = shape->first_event;
  }

  const xcb_query_extension_reply_t *randr = xcb_get_extension_data(wm_connection(), &xcb_randr_id);
  if (randr && randr->present)
  {
    g_randr_event = randr->first_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY;
    xcb_randr_select_input(wm_connection(), swell_xcb_screen(wm_connection())->root,
        XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);
  }
  g_wm->on_unhandled_event = bridge_handle_event;
  g_wm->dnd_init();
  const xcb_query_extension_reply_t *fixes = xcb_get_extension_data(wm_connection(), &xcb_xfixes_id);
  if (fixes && fixes->present)
  {
    g_cursor_event_base = fixes->first_event;
    xcb_xfixes_select_cursor_input(wm_connection(), swell_xcb_screen(wm_connection())->root,
        XCB_XFIXES_CURSOR_NOTIFY_MASK_DISPLAY_CURSOR);
    xcb_flush(wm_connection());
  }
}

static void detach_view(XWaylandBridge *bridge)
{
#ifdef SWELL_WAYLAND_VST3
  if (bridge->native) swell_vst3_position(bridge->native, NULL);
#endif
  Capture *c = bridge->cap;
  if (c)
  {
    for (int button = 1; button < 32; ++button)
      if (c->view_buttons & (1u << button)) fake_button(c->connection, button, false);
    set_editor_buttons(c, 0);
    dismiss_popups(c);
    while (c->popups.GetSize()) canvas_remove_popup(c, c->popups.GetLast()->x11_win);
    for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
    {
      Capture::ModalWin &m = *c->modals.Get(modal_idx);
      for (int button = 1; button < 32; ++button)
        if (m.buttons & (1u << button)) fake_button(c->connection, button, false);
      m.buttons = 0;
      SWELL_WaylandView *view = m.view;
      m.view = NULL;
      if (view) swell_wayland_view_destroy(view);
    }
    xcb_flush(c->connection);
  }
  SWELL_WaylandView *view = bridge->view;
  bridge->view = NULL;
  bridge->placed = false;
  if (c) c->view = NULL;
  if (view) swell_wayland_view_destroy(view);
}

static void xw_destroy(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge) return;
#ifdef SWELL_WAYLAND_VST3
  swell_vst3_destroy_parent(bridge->native);
  bridge->native = NULL;
#endif
  g_source_destroy(bridge->event_source);
  g_source_unref(bridge->event_source);
  KillTimer(hwnd, 1);
  const xcb_window_t plugin = bridge->cap ? bridge->cap->plugin_win : XCB_NONE;
  if (bridge->cap)
  {
    cleanup_capture(bridge->cap);
    bridge->cap = NULL;
  }
  if (bridge->view) swell_wayland_view_destroy(bridge->view);
  if (bridge->connection)
  {
    xcb_query_tree_reply_t *tree =
        xcb_query_tree_reply(bridge->connection, xcb_query_tree(bridge->connection, bridge->parent), NULL);
    if (tree)
    {
      const xcb_window_t *children = xcb_query_tree_children(tree);
      const int count = xcb_query_tree_children_length(tree);
      int child_index = 0;
      while (child_index < count && children[child_index] != plugin) ++child_index;
      if (plugin && child_index == count)
        xcb_xfixes_change_save_set(bridge->connection, XCB_SET_MODE_DELETE, XCB_XFIXES_SAVE_SET_TARGET_ROOT,
            XCB_XFIXES_SAVE_SET_MAPPING_UNMAP, plugin);
      for (int i = 0; i < count; ++i)
        xcb_xfixes_change_save_set(bridge->connection, XCB_SET_MODE_INSERT, XCB_XFIXES_SAVE_SET_TARGET_ROOT,
            XCB_XFIXES_SAVE_SET_MAPPING_UNMAP, children[i]);
      swell_xcb_sync(bridge->connection);
      free(tree);
    }
    xcb_render_util_disconnect(bridge->connection);
    xcb_flush(bridge->connection);
    xcb_disconnect(bridge->connection);
  }
  hwnd->m_private_data = 0;
  g_bridges.Delete(hwnd);
  delete bridge;
}

static void xwayland_disconnected()
{
  while (g_captures.GetSize())
  {
    Capture *c = g_captures.Enumerate(0);
    if (c->hwnd) xw_destroy(c->hwnd);
    else cleanup_capture(c);
  }
}

static void xw_size(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge) return;
#ifdef SWELL_WAYLAND_VST3
  if (bridge->native)
  {
    swell_vst3_position(bridge->native, hwnd);
    return;
  }
#endif
  if (bridge->external_gl) return;
  if (!IsWindowVisible(hwnd))
  {
    detach_view(bridge);
    return;
  }
  HWND top = hwnd->m_parent;
  while (top && !top->m_oswindow) top = top->m_parent;
  if (!top)
  {
    detach_view(bridge);
    return;
  }
  hwnd->Retain();
  top->Retain();
  POINT origin = {0, 0};
  ClientToScreen(hwnd, &origin);
  HWND current = hwnd->m_parent;
  while (current && !current->m_oswindow) current = current->m_parent;
  if (hwnd->m_hashaddestroy || top->m_hashaddestroy || current != top ||
      !g_bridges.Exists(hwnd) || bridge->external_gl)
  {
    top->Release();
    hwnd->Release();
    return;
  }
  const RECT size = hwnd->m_position;
  const int width = wdl_max(size.right - size.left, 1), height = wdl_max(size.bottom - size.top, 1);
  RECT visible = {origin.x, origin.y, origin.x + width, origin.y + height};
  bool valid = true;
  for (HWND parent = hwnd->m_parent; parent;)
  {
    parent->Retain();
    RECT client;
    GetClientRect(parent, &client);
    POINT point = {0, 0};
    if (!parent->m_hashaddestroy && !hwnd->m_hashaddestroy) ClientToScreen(parent, &point);
    valid = !parent->m_hashaddestroy && !hwnd->m_hashaddestroy;
    if (valid)
    {
      visible.left = max(visible.left, point.x + client.left);
      visible.top = max(visible.top, point.y + client.top);
      visible.right = min(visible.right, point.x + client.right);
      visible.bottom = min(visible.bottom, point.y + client.bottom);
    }
    HWND next = valid && parent != top ? parent->m_parent : NULL;
    parent->Release();
    if (!valid) break;
    parent = next;
  }
  current = hwnd->m_parent;
  while (current && !current->m_oswindow) current = current->m_parent;
  if (!valid || top->m_hashaddestroy || current != top || !g_bridges.Exists(hwnd) ||
      bridge->external_gl)
  {
    top->Release();
    hwnd->Release();
    return;
  }
  const bool empty = visible.right <= visible.left || visible.bottom <= visible.top;
  bridge->source_x = visible.left - origin.x;
  bridge->source_y = visible.top - origin.y;
  RECT r = {visible.left - top->m_position.left, visible.top - top->m_position.top,
      visible.right - top->m_position.left, visible.bottom - top->m_position.top};
  if (bridge->host != top)
  {
    detach_view(bridge);
    bridge->host = top;
  }
  if (!empty && !bridge->view)
    bridge->view =
        swell_wayland_view_create(hwnd, NULL, &r, SWELL_WAYLAND_SUBSURFACE, &editor_callbacks, hwnd);
  else if (!empty)
    swell_wayland_view_move(bridge->view, &r);
  if (empty && bridge->cap && bridge->cap->view_buttons)
  {
    for (int button = 1; button < 32; ++button)
      if (bridge->cap->view_buttons & (1u << button)) fake_button(bridge->connection, button, false);
    set_editor_buttons(bridge->cap, 0);
    xcb_flush(bridge->connection);
  }
  if (bridge->view) swell_wayland_view_show(bridge->view, !empty && IsWindowVisible(hwnd));
  const bool changed = !bridge->has_last_size_pos || memcmp(&size, &bridge->last_size_pos, sizeof(size));
  Capture *c = bridge->cap;
  if (changed)
  {
    if (c && c->popup_canvas)
    {
      const uint32_t dimensions[] = {(uint32_t)width, (uint32_t)height};
      xcb_configure_window(wm_connection(), bridge->parent,
          XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, dimensions);
      xcb_flush(wm_connection());
    }
    else
      place_container(bridge, width, height);
  }
  if (c)
  {
    c->view = bridge->view;
    c->source_x = bridge->source_x;
    c->source_y = bridge->source_y;
    if (changed) refresh_pixmap(c);
    for (int modal_idx = 0; modal_idx < c->modals.GetSize(); ++modal_idx)
    {
      Capture::ModalWin &m = *c->modals.Get(modal_idx);
      if (!m.view && c->view)
      {
        xcb_get_geometry_reply_t *geometry =
            xcb_get_geometry_reply(c->connection, xcb_get_geometry(c->connection, m.x11_win), NULL);
        if (geometry)
        {
          modal_create_view(m, geometry->width, geometry->height);
          free(geometry);
        }
      }
    }
    refresh_native_offset(c);
    canvas_update_input(c);
  }
  bridge->placed = empty || (bridge->view && swell_wayland_view_surface(bridge->view));
  bridge->last_size_pos = size;
  bridge->has_last_size_pos = true;
  top->Release();
  hwnd->Release();
}

static void xw_drop_files(HWND hwnd, HDROP files)
{
  auto found = g_bridges.Get(hwnd);
  if (!found || !g_wm) return;
  XWaylandBridge *bridge = found;
  POINT point;
  DragQueryPoint(files, &point);
  xcb_connection_t *connection = wm_connection();
  const xcb_window_t root = swell_xcb_screen(connection)->root;
  if (!swell_xcb_translate(connection, bridge->parent, root, point.x, point.y, &point.x, &point.y)) return;
  xcb_window_t target = XCB_NONE, window = bridge->parent;
  unsigned version = 0;
  while (window)
  {
    xcb_get_property_reply_t *property = xcb_get_property_reply(connection,
        xcb_get_property(connection, false, window, g_wm->atoms().XdndAware, XCB_ATOM_ATOM, 0, 1), NULL);
    if (property && property->format == 32 && xcb_get_property_value_length(property) == 4)
    {
      target = window;
      version = *(const uint32_t *)xcb_get_property_value(property);
    }
    free(property);
    window = child_at(connection, root, window, point);
  }
  if (!target || version < 3) return;
  WDL_FastString uris;
  WDL_TypedBuf<char> path;
  const UINT count = DragQueryFile(files, 0xffffffff, NULL, 0);
  for (UINT i = 0; i < count; ++i)
  {
    const UINT length = DragQueryFile(files, i, NULL, 0);
    if (!path.Resize(length + 1)) return;
    DragQueryFile(files, i, path.Get(), length + 1);
    gchar *uri = g_filename_to_uri(path.Get(), NULL, NULL);
    if (uri)
    {
      uris.Append(uri);
      uris.Append("\r\n");
      g_free(uri);
    }
  }
  g_wm->drop_files(target, point, uris, version);
}

static LRESULT xw_bridge_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  switch (msg)
  {
    case WM_DROPFILES:
      xw_drop_files(hwnd, (HDROP)wParam);
      break;
    case WM_DESTROY:
      xw_destroy(hwnd);
      break;
    case WM_USER+1000:
      if (wParam && lParam)
      {
        XWaylandBridge *bridge = g_bridges.Get(hwnd);
        xcb_window_t child = bridge ? first_child(bridge->connection, bridge->parent) : XCB_NONE;
        if (!child) break;
        xcb_get_geometry_reply_t *geometry = xcb_get_geometry_reply(
            bridge->connection, xcb_get_geometry(bridge->connection, child), NULL);
        if (geometry)
        {
          *(int *)(INT_PTR)wParam = geometry->width;
          *(int *)(INT_PTR)lParam = geometry->height;
          free(geometry);
        }
      }
      break;
    case WM_TIMER:
      if (wParam == 1) try_create_plugin(hwnd);
      else if (wParam == 1010)
      {
        XWaylandBridge *bridge = g_bridges.Get(hwnd);
        RECT r;
        GetClientRect(hwnd, &r);
        if (bridge && r.right > 0 && r.bottom > 0 && !xcb_connection_has_error(bridge->connection))
        {
          xcb_connection_t *conn = bridge->connection;
          xcb_window_t child = first_child(conn, bridge->parent);
          if (!child) break;
          xcb_size_hints_t hints = {};
          xcb_icccm_get_wm_normal_hints_reply(conn, xcb_icccm_get_wm_normal_hints(conn, child), &hints, NULL);
          if (hints.flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE)
          {
            r.right = max(r.right, hints.min_width);
            r.bottom = max(r.bottom, hints.min_height);
          }
          if (hints.flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE)
          {
            if (hints.max_width > 0) r.right = min(r.right, hints.max_width);
            if (hints.max_height > 0) r.bottom = min(r.bottom, hints.max_height);
          }
          const uint32_t size[] = {(uint32_t)r.right, (uint32_t)r.bottom};
          xcb_configure_window(conn, child, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
          xcb_flush(conn);
        }
        KillTimer(hwnd, wParam);
      }
      break;
    case WM_MOVE:
    case WM_SIZE:
      xw_size(hwnd);
      break;
  }
  return 0;
}

static void update_children(HWND hwnd, bool attach)
{
  WDL_PtrList<HWND__> windows;
  for (const auto &kv : g_bridges)
    if ((kv.key == hwnd || IsChild(hwnd, kv.key)) && windows.Add(kv.key)) kv.key->Retain();
  for (int i = 0; i < windows.GetSize(); ++i)
  {
    HWND child = windows.Get(i);
    XWaylandBridge *bridge = g_bridges.Get(child);
    if (!child->m_hashaddestroy && bridge && (child == hwnd || IsChild(hwnd, child)))
    {
      if (attach)
      {
        xw_size(child);
        try_create_plugin(child);
      }
      else
        detach_view(bridge);
    }
    child->Release();
  }
}

void xw_bridge_attach_children(HWND hwnd)
{
  update_children(hwnd, true);
}

void xw_bridge_detach_children(HWND hwnd)
{
  update_children(hwnd, false);
}

bool xw_bridge_set_external_gl(HWND hwnd, bool enabled)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge) return true;
  if (bridge->external_gl == enabled) return true;
  bridge->external_gl = enabled;
  if (enabled)
  {
    KillTimer(hwnd, 1);
    detach_view(bridge);
  }
  else
  {
    xw_size(hwnd);
    if (!g_bridges.Exists(hwnd)) return false;
    SetTimer(hwnd, 1, 100, NULL);
    try_create_plugin(hwnd);
  }
  return g_bridges.Exists(hwnd);
}

HWND xw_bridge_create(HWND parent, void **wref, const RECT *rect, const char *bridge_class_name)
{
  *wref = NULL;
  if (!g_wm) init_private_xwayland();
  xcb_connection_t *connection = g_wm ? xcb_connect(XWaylandWM::display_name(), NULL) : NULL;
  if (!connection || xcb_connection_has_error(connection))
  {
    if (connection) xcb_disconnect(connection);
    HWND hwnd = new HWND__(parent, 0, rect, NULL, false, NULL);
    hwnd->m_classname = bridge_class_name;
    return hwnd;
  }
  const auto composite = xcb_composite_query_version(connection, 0, 4);
  const auto damage = xcb_damage_query_version(connection, 1, 1);
  const auto fixes = xcb_xfixes_query_version(connection, 5, 0);
  const auto randr = xcb_randr_query_version(connection, 1, 5);
  const auto xkb = xcb_xkb_use_extension(connection, 1, 0);
  free(xcb_composite_query_version_reply(connection, composite, NULL));
  free(xcb_damage_query_version_reply(connection, damage, NULL));
  free(xcb_xfixes_query_version_reply(connection, fixes, NULL));
  free(xcb_randr_query_version_reply(connection, randr, NULL));
  free(xcb_xkb_use_extension_reply(connection, xkb, NULL));
  xcb_screen_t *screen = swell_xcb_screen(connection);
  const int width = wdl_max(rect->right - rect->left, 1), height = wdl_max(rect->bottom - rect->top, 1);
  const xcb_window_t container = xcb_generate_id(connection);
  const uint32_t attributes[] = {screen->white_pixel, XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE};
  xcb_create_window(connection, XCB_COPY_FROM_PARENT, container, screen->root, 0, 0, width, height, 0,
      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, attributes);
  xcb_icccm_wm_hints_t hints = {};
  xcb_icccm_wm_hints_set_input(&hints, false);
  xcb_icccm_set_wm_hints(connection, container, &hints);
  xcb_map_window(connection, container);
  xcb_flush(connection);
  HWND hwnd = new HWND__(parent, 0, rect, NULL, true, xw_bridge_proc);
  hwnd->m_classname = bridge_class_name;
  XWaylandBridge *bridge = new XWaylandBridge();
  bridge->connection = connection;
  bridge->event_source = watch_xcb_connection(connection, container);
  bridge->parent = container;
  hwnd->m_private_data = (INT_PTR)bridge;
  g_bridges.Insert(hwnd, bridge);
  *wref = (void *)(uintptr_t)container;
  hwnd->Retain();
  xw_size(hwnd);
  if (hwnd->m_hashaddestroy || !g_bridges.Exists(hwnd))
  {
    *wref = NULL;
    hwnd->Release();
    return NULL;
  }
  if (!bridge->has_last_size_pos)
    place_container(bridge, width, height);
  SetTimer(hwnd, 1, 100, NULL);
  hwnd->Release();
  return hwnd;
}

#ifdef SWELL_WAYLAND_VST3
HWND swell_vst3_find_parent(void *xid)
{
  for (const auto &entry : g_bridges)
    if (entry.val->parent == (uintptr_t)xid && !entry.val->native && !entry.val->cap && !entry.val->external_gl)
    {
      HWND hwnd = entry.key;
      XWaylandBridge *bridge = entry.val;
      bridge->native = swell_vst3_create_parent();
      if (!bridge->native) return NULL;
      hwnd->Retain();
      KillTimer(hwnd, 1);
      detach_view(bridge);
      if (!hwnd->m_hashaddestroy) xw_size(hwnd);
      const bool valid = !hwnd->m_hashaddestroy && g_bridges.Get(hwnd) == bridge;
      hwnd->Release();
      return valid ? hwnd : NULL;
    }
  return NULL;
}

void swell_vst3_unbind(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge || !bridge->native) return;
  swell_vst3_destroy_parent(bridge->native);
  bridge->native = NULL;
  if (!hwnd->m_hashaddestroy) SetTimer(hwnd, 1, 100, NULL);
}

SWELL_VST3Parent *swell_vst3_parent_view(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  return bridge ? bridge->native : NULL;
}
#endif

bool xw_bridge_key_wanted_by_host(HWND hwnd, uint32_t code, unsigned state)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge || bridge->external_gl) return false;
  Capture *c = bridge->cap;
  if (c && (c->popups.GetSize() || c->modals.GetSize())) return false;
  void *hook = GetProp(hwnd, "SWELL_XBRIDGE_KBHOOK_CHECK");
  HWND parent = hook ? GetParent(hwnd) : NULL;
  if (!parent) return false;
  if (!bridge->native && input_focus_in(bridge->connection, bridge->parent)) return false;
  hwnd->Retain();
  const bool handled = SendMessage(parent, (UINT)(INT_PTR)hook, code, state) != 0;
  const bool valid = !hwnd->m_hashaddestroy && g_bridges.Get(hwnd) == bridge && GetFocus() == hwnd;
  hwnd->Release();
  return handled || !valid;
}

bool xw_bridge_forward_key(HWND hwnd, uint32_t code, uint32_t sym, unsigned state, bool down)
{
  auto bridge = g_bridges.Get(hwnd);
  if (bridge != NULL && bridge->external_gl) return false;
  return capture_key(capture_for_hwnd(hwnd), down, code, sym, state);
}
