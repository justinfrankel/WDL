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
#include "xdg-shell-client-protocol.h"
#include "xdg-dialog-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include <xkbcommon/xkbcommon-keysyms.h>
#include <cairo.h>
#include <libdecor.h>
#include <X11/Xlib.h>
#include <X11/cursorfont.h>
#include <X11/extensions/recordconst.h>
#include <xcb/composite.h>
#include <xcb/damage.h>
#include <xcb/randr.h>
#include <xcb/record.h>
#include <xcb/res.h>
#include <xcb/shape.h>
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
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <numeric>
#include "swell-xwayland-bridge.h"
#include "swell-wayland.h"
#include "swell-internal.h"
#include "../assocarray.h"
#include "../wdlstring.h"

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
    if (strncmp(*p, "WAYLAND_SOCKET=", 15) && strncmp(*p, "DISPLAY=", 8) && strncmp(*p, "LIBEI_SOCKET=", 13) &&
        strncmp(*p, "XDG_ACTIVATION_TOKEN=", 21) && strncmp(*p, "DESKTOP_STARTUP_ID=", 19))
      env.Add(*p);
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
  int wm[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wm) < 0) return -1;
  const int wayland = swell_xwl_raw_start(swell_wayland_display());
  pid_t pid = -1;
  if (wayland >= 0)
  {
    pid = launch_xwayland(wm[1], wayland, socket_path);
    close(wayland);
    if (pid < 0) swell_xwl_stop();
  }
  close(wm[1]);
  if (pid < 0) close(wm[0]);
  else *wm_fd = wm[0];
  return pid;
}

struct WMAtoms : xcb_ewmh_connection_t
{
  xcb_atom_t WM_DELETE_WINDOW, WM_TAKE_FOCUS, WM_STATE, WM_S0;
  xcb_atom_t surface_id, _REAPERX_TIMESTAMP, _XEMBED_INFO;
  xcb_atom_t XdndSelection, XdndAware, XdndEnter, XdndPosition;
  xcb_atom_t XdndStatus, XdndDrop, XdndFinished, XdndLeave, XdndActionCopy;
  xcb_atom_t uri_list, dnd_data, targets, motif_hints;
  xcb_atom_t clipboard, timestamp, text, plain, utf8;

  bool is_menu(xcb_atom_t type) const
  {
    return type == _NET_WM_WINDOW_TYPE_POPUP_MENU ||
        type == _NET_WM_WINDOW_TYPE_MENU || type == _NET_WM_WINDOW_TYPE_DROPDOWN_MENU;
  }
};

#define WM_STATE_WITHDRAWN 0
#define WM_STATE_NORMAL 1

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
  xcb_atom_t window_type_atom(xcb_connection_t *connection, xcb_window_t window) const;
  WindowType window_type(xcb_window_t window, bool override_redirect);
  bool window_decorated(xcb_connection_t *connection, xcb_window_t window) const;
  void read_map_state(xcb_connection_t *connection, xcb_window_t w, WMWindowState &st) const;
  bool is_toplevel(xcb_connection_t *connection, xcb_window_t w, xcb_atom_t type, const WMWindowState *st) const;
  bool can_close(xcb_window_t window) const
  {
    const WMWindowState *state = states_.GetPtr(window);
    return state && state->can_close;
  }
  int xembed_mapped(xcb_connection_t *connection, xcb_window_t window) const;

  static XWaylandWM *init_bridge_wm();
  static const char *display_name();

  void announce_wm(xcb_window_t support_win);
  void offer_clipboard(bool text, bool reclaim = false);

  void handle_event(xcb_generic_event_t *ev, xcb_window_t container);

  xcb_window_t active_window() const { return g_atomic_int_get(&active_window_); }
  void set_active_window(xcb_window_t window);
  void send_take_focus(xcb_window_t w, xcb_timestamp_t t);
  bool handle_root_event(xcb_connection_t *connection, xcb_generic_event_t *request, bool modal = false) const;
  void redirect_root(bool enable);
  void set_wm_state(xcb_connection_t *connection, xcb_window_t window, int state) const;

  void dnd_init();

  bool dnd_has_pending() const { return dnd_pending_; }

  bool dnd_take_pending_path(char *out, size_t outsz);

  void dnd_release_source_button(xcb_connection_t *connection);

  void drop_files(xcb_window_t target, POINT point, const WDL_FastString &uris, unsigned version);

private:
  void handle_bridge_event(xcb_generic_event_t *ev, xcb_window_t container);
  void init_atoms();
  void read_wm_protocols(xcb_connection_t *connection, xcb_window_t w, WMWindowState &st) const;

  void mapped(xcb_window_t window);

  bool dnd_handle_event(xcb_generic_event_t *ev);
  void dnd_catcher_show(bool on);
  void dnd_send_status(xcb_window_t src, bool accept);
  void dnd_send_finished(xcb_window_t src, bool accepted);
  void dnd_reset_payload();
  bool drop_handle_event(xcb_generic_event_t *ev);
  void clipboard_request(const xcb_selection_request_event_t &request);
  static void clipboard_text(void *data, const char *text, size_t size);
  void drop_finish();
  static gboolean drop_timeout(gpointer data);

  xcb_connection_t *connection_;
  xcb_window_t root_;
  WMAtoms atoms_ = {};
  xcb_window_t pending_focus_ = XCB_NONE;
  uint16_t focus_sequence_ = 0;
  WDL_KeyedArrayImpl<xcb_window_t, WMWindowState> states_;
  xcb_window_t support_win_ = XCB_NONE;
  bool clipboard_has_text_ = false;
  gint clipboard_time_ = XCB_CURRENT_TIME;
  xcb_connection_t *clipboard_connection_ = NULL;
  gint active_window_ = -1;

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
static void start_worker();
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
  return xcb_source->event || xcb_source->poll.revents;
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
    g_wm->handle_event(ev, xcb_source->parent);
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

static GSource *watch_xcb_connection(
    xcb_connection_t *connection, xcb_window_t parent = XCB_NONE, GMainContext *context = NULL)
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
  g_source_attach(source, context);
  return source;
}

const char *XWaylandWM::display_name()
{
  return s_xwayland_display;
}

static gboolean xwayland_exited(gint control, GIOCondition, gpointer data)
{
  close_xwayland(control, GPOINTER_TO_INT(data));
  xwayland_disconnected();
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
    swell_xwl_stop();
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
      {"WL_SURFACE_ID", &atoms_.surface_id},
      {"_REAPERX_TIMESTAMP", &atoms_._REAPERX_TIMESTAMP}, {"_XEMBED_INFO", &atoms_._XEMBED_INFO},
      {"XdndSelection", &atoms_.XdndSelection}, {"XdndAware", &atoms_.XdndAware},
      {"XdndEnter", &atoms_.XdndEnter}, {"XdndPosition", &atoms_.XdndPosition},
      {"XdndStatus", &atoms_.XdndStatus}, {"XdndDrop", &atoms_.XdndDrop},
      {"XdndFinished", &atoms_.XdndFinished}, {"XdndLeave", &atoms_.XdndLeave},
      {"XdndActionCopy", &atoms_.XdndActionCopy}, {"text/uri-list", &atoms_.uri_list},
      {"XWB_DND_DATA", &atoms_.dnd_data}, {"TARGETS", &atoms_.targets},
      {"CLIPBOARD", &atoms_.clipboard}, {"TIMESTAMP", &atoms_.timestamp}, {"TEXT", &atoms_.text},
      {"text/plain", &atoms_.plain}, {"text/plain;charset=utf-8", &atoms_.utf8},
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
  char resources[64];
  const int length = snprintf(resources, sizeof(resources), "Xcursor.size:\t%d\n", swell_wayland_cursor_size());
  xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, root_, XCB_ATOM_RESOURCE_MANAGER,
      XCB_ATOM_STRING, 8, length, resources);
  redirect_root(true);
  const uint32_t support_mask =
      XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE;
  xcb_change_window_attributes(connection_, support_win, XCB_CW_EVENT_MASK, &support_mask);
  xcb_composite_redirect_subwindows(connection_, root_, XCB_COMPOSITE_REDIRECT_MANUAL);
  xcb_set_selection_owner(connection_, support_win, atoms_.WM_S0, XCB_CURRENT_TIME);
  xcb_flush(connection_);
}

void XWaylandWM::redirect_root(bool enable)
{
  const uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE |
                        (enable ? XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT : 0);
  xcb_change_window_attributes(connection_, root_, XCB_CW_EVENT_MASK, &mask);
}

void XWaylandWM::set_active_window(xcb_window_t window)
{
  if (active_window() == window) return;
  g_atomic_int_set(&active_window_, window);
  xcb_ewmh_set_active_window(&atoms_, 0, window);
  xcb_flush(connection_);
}

static bool input_hint(xcb_connection_t *connection, xcb_get_property_cookie_t request)
{
  xcb_icccm_wm_hints_t hints;
  return !xcb_icccm_get_wm_hints_reply(connection, request, &hints, NULL) ||
      !(hints.flags & XCB_ICCCM_WM_HINT_INPUT) || hints.input;
}

void XWaylandWM::handle_event(xcb_generic_event_t *ev, xcb_window_t container)
{
  const uint8_t type = ev->response_type & 0x7f;
  if (container == support_win_)
  {
    if (type == XCB_SELECTION_REQUEST)
    {
      const auto &request = *(xcb_selection_request_event_t *)ev;
      if (request.selection == atoms_.clipboard && request.owner == support_win_) clipboard_request(request);
    }
    return;
  }
  if (drop_handle_event(ev) || dnd_handle_event(ev)) return;
  if (type == XCB_MAP_REQUEST) start_worker();
  if (handle_root_event(connection_, ev)) return;
  switch (type)
  {
    case XCB_MAP_NOTIFY:
    {
      const xcb_map_notify_event_t *map = (xcb_map_notify_event_t *)ev;
      if (!map->override_redirect && map->event == root_ &&
          (map->window & ~xcb_get_setup(connection_)->resource_id_mask) != xcb_get_setup(connection_)->resource_id_base)
        mapped(map->window);
      break;
    }
    case XCB_UNMAP_NOTIFY:
    case XCB_DESTROY_NOTIFY:
    {
      const xcb_window_t window = type == XCB_DESTROY_NOTIFY ?
          ((xcb_destroy_notify_event_t *)ev)->window : ((xcb_unmap_notify_event_t *)ev)->window;
      if (type == XCB_DESTROY_NOTIFY)
        states_.Delete(window);
      else if (states_.Exists(window))
        set_wm_state(connection_, window, WM_STATE_WITHDRAWN);
      if (pending_focus_ == window) pending_focus_ = XCB_NONE;
      break;
    }
    case XCB_PROPERTY_NOTIFY:
    {
      xcb_property_notify_event_t *property = (xcb_property_notify_event_t *)ev;
      if (property->window == support_win_ && property->atom == atoms_._REAPERX_TIMESTAMP)
      {
        if (property->sequence != focus_sequence_) return;
        WMWindowState *state = states_.GetPtr(pending_focus_);
        if (state != NULL)
        {
          if (state->input_hint)
            xcb_set_input_focus(connection_, XCB_INPUT_FOCUS_PARENT, pending_focus_, property->time);
          if (state->take_focus) send_take_focus(pending_focus_, property->time);
        }
        pending_focus_ = XCB_NONE;
        return;
      }
      WMWindowState *state = states_.GetPtr(property->window);
      if (state != NULL)
      {
        if (property->atom == atoms_.WM_PROTOCOLS) read_wm_protocols(connection_, property->window, *state);
        if (property->atom == XCB_ATOM_WM_HINTS)
          state->input_hint = input_hint(connection_, xcb_icccm_get_wm_hints(connection_, property->window));
      }
      break;
    }
  }
  handle_bridge_event(ev, container);
}

void XWaylandWM::read_map_state(xcb_connection_t *connection, xcb_window_t w, WMWindowState &st) const
{
  const auto time = xcb_get_property(connection, false, w, atoms_._NET_WM_USER_TIME, XCB_ATOM_CARDINAL, 0, 1);
  const auto hints = xcb_icccm_get_wm_hints(connection, w);
  read_wm_protocols(connection, w, st);
  st.input_hint = input_hint(connection, hints);
  auto *reply = xcb_get_property_reply(connection, time, NULL);
  const bool activate = !reply || reply->format != 32 || !reply->value_len ||
      *(const uint32_t *)xcb_get_property_value(reply);
  free(reply);
  st.focus_on_map = activate && (st.input_hint || st.take_focus);
}

void XWaylandWM::mapped(xcb_window_t window)
{
  const bool track = !states_.Exists(window);
  xcb_get_window_attributes_cookie_t request;
  if (track) request = xcb_get_window_attributes(connection_, window);
  WMWindowState state;
  read_map_state(connection_, window, state);
  states_.Insert(window, state);

  if (track)
  {
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    auto *attributes = xcb_get_window_attributes_reply(connection_, request, NULL);
    if (attributes)
    {
      mask |= attributes->your_event_mask;
      free(attributes);
    }
    xcb_change_window_attributes(connection_, window, XCB_CW_EVENT_MASK, &mask);
  }
  set_wm_state(connection_, window, WM_STATE_NORMAL);
  if (!state.focus_on_map) return;
  pending_focus_ = window;
  focus_sequence_ = xcb_change_property(connection_, XCB_PROP_MODE_APPEND, support_win_,
      atoms_._REAPERX_TIMESTAMP, XCB_ATOM_ATOM, 32, 0, NULL).sequence;
}

bool XWaylandWM::handle_root_event(xcb_connection_t *connection, xcb_generic_event_t *request, bool modal) const
{
  const int type = request->response_type & 0x7f;
  if (type == XCB_MAP_REQUEST)
  {
    xcb_map_window(connection, ((xcb_map_request_event_t *)request)->window);
    return true;
  }
  if (type != XCB_CONFIGURE_REQUEST) return false;
  auto *ev = (xcb_configure_request_event_t *)request;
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
  if (modal) mask &= ~position;
  else if (!(mask & position))
  {
    xcb_size_hints_t hints = {};
    if (xcb_icccm_get_wm_normal_hints_reply(
            connection, xcb_icccm_get_wm_normal_hints(connection, ev->window), &hints, NULL) &&
        (hints.flags & (XCB_ICCCM_SIZE_HINT_P_POSITION | XCB_ICCCM_SIZE_HINT_US_POSITION)))
    {
      values.x = hints.x;
      values.y = hints.y;
      mask |= position;
    }
  }
  if (mask) xcb_configure_window_aux(connection, ev->window, mask, &values);
  xcb_get_geometry_reply_t *geometry =
      xcb_get_geometry_reply(connection, xcb_get_geometry(connection, ev->window), NULL);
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
    xcb_send_event(connection, false, ev->window, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char *)&event);
    free(geometry);
  }
  xcb_flush(connection);
  return true;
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

void XWaylandWM::set_wm_state(xcb_connection_t *connection, xcb_window_t w, int state) const
{
  const uint32_t data[] = {(uint32_t)state, XCB_NONE};
  xcb_change_property(connection, XCB_PROP_MODE_REPLACE, w, atoms_.WM_STATE, atoms_.WM_STATE, 32, 2, data);
}

void XWaylandWM::read_wm_protocols(xcb_connection_t *connection, xcb_window_t w, WMWindowState &st) const
{
  st.take_focus = st.can_close = false;
  xcb_icccm_get_wm_protocols_reply_t protocols;
  if (!xcb_icccm_get_wm_protocols_reply(
          connection, xcb_icccm_get_wm_protocols(connection, w, atoms_.WM_PROTOCOLS), &protocols, NULL))
    return;
  for (uint32_t i = 0; i < protocols.atoms_len; ++i)
    if (protocols.atoms[i] == atoms_.WM_TAKE_FOCUS) st.take_focus = true;
    else if (protocols.atoms[i] == atoms_.WM_DELETE_WINDOW) st.can_close = true;
  xcb_icccm_get_wm_protocols_reply_wipe(&protocols);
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

static bool same_x_client(xcb_connection_t *connection, xcb_window_t a, xcb_window_t b)
{
  return !((a ^ b) & ~xcb_get_setup(connection)->resource_id_mask);
}

static bool matches_pid(uint32_t window_pid, uint32_t gui_pid, bool include_child_processes)
{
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

bool XWaylandWM::owns_window(xcb_window_t window, xcb_window_t gui, bool include_child_processes)
{
  if (!window || !gui) return false;
  uint32_t window_pid = 0, gui_pid = 0;
  xcb_get_property_cookie_t a = xcb_ewmh_get_wm_pid(&atoms_, window);
  xcb_get_property_cookie_t b = xcb_ewmh_get_wm_pid(&atoms_, gui);
  xcb_ewmh_get_cardinal_reply(&atoms_, a, &window_pid, NULL);
  xcb_ewmh_get_cardinal_reply(&atoms_, b, &gui_pid, NULL);
  if ((!window_pid || !gui_pid) && same_x_client(connection_, window, gui)) return true;
  if (!window_pid) window_pid = client_pid(connection_, window);
  if (!gui_pid) gui_pid = client_pid(connection_, gui);
  return matches_pid(window_pid, gui_pid, include_child_processes);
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

static bool window_is_visible(xcb_connection_t *connection, xcb_window_t window)
{
  const auto attributes = xcb_get_window_attributes(connection, window);
  const bool empty = window_shape_empty(connection, window);
  auto *attr = xcb_get_window_attributes_reply(connection, attributes, NULL);
  const bool visible = attr && attr->map_state == XCB_MAP_STATE_VIEWABLE && !empty;
  free(attr);
  return visible;
}

int XWaylandWM::xembed_mapped(xcb_connection_t *connection, xcb_window_t window) const
{
  const xcb_atom_t atom = atoms_._XEMBED_INFO;
  xcb_get_property_reply_t *reply = xcb_get_property_reply(
      connection, xcb_get_property(connection, false, window, atom, atom, 0, 2), NULL);
  int mapped = -1;
  if (reply && reply->type == atom && reply->format == 32 && reply->value_len >= 2)
    mapped = ((const uint32_t *)xcb_get_property_value(reply))[1] & 1;
  free(reply);
  return mapped;
}

xcb_atom_t XWaylandWM::window_type_atom(xcb_connection_t *connection, xcb_window_t window) const
{
  const auto request =
      xcb_get_property(connection, false, window, atoms_._NET_WM_WINDOW_TYPE, XCB_ATOM_ATOM, 0, UINT32_MAX);
  xcb_get_property_reply_t *reply = xcb_get_property_reply(connection, request, NULL);
  xcb_atom_t type = XCB_NONE;
  if (reply && reply->type == XCB_ATOM_ATOM && reply->format == 32 && reply->value_len)
  {
    type = atoms_._NET_WM_WINDOW_TYPE_NORMAL;
    const auto *types = (const xcb_atom_t *)xcb_get_property_value(reply);
    for (uint32_t i = 0; i < reply->value_len; ++i)
    {
      const xcb_atom_t candidate = types[i];
      if (candidate == atoms_._NET_WM_WINDOW_TYPE_DND)
      {
        type = candidate;
        break;
      }
      if (type == atoms_._NET_WM_WINDOW_TYPE_NORMAL &&
          (candidate == atoms_._NET_WM_WINDOW_TYPE_DIALOG || candidate == atoms_._NET_WM_WINDOW_TYPE_UTILITY ||
              candidate == atoms_._NET_WM_WINDOW_TYPE_TOOLTIP || candidate == atoms_._NET_WM_WINDOW_TYPE_COMBO ||
              atoms_.is_menu(candidate)))
        type = candidate;
    }
  }
  free(reply);
  return type;
}

XWaylandWM::WindowType XWaylandWM::window_type(xcb_window_t window, bool override_redirect)
{
  const xcb_atom_t type = window_type_atom(connection_, window);
  if (type == atoms_._NET_WM_WINDOW_TYPE_DND) return DRAG_ICON;
  if (atoms_.is_menu(type) || type == atoms_._NET_WM_WINDOW_TYPE_TOOLTIP) return POPUP;
  if (override_redirect) return xembed_mapped(connection_, window) == 1 ? XEMBED_POPUP : POPUP;
  if (type == atoms_._NET_WM_WINDOW_TYPE_COMBO) return POPUP;
  return is_toplevel(connection_, window, type, states_.GetPtr(window)) ? NORMAL : POPUP;
}

bool XWaylandWM::is_toplevel(xcb_connection_t *connection, xcb_window_t w, xcb_atom_t type,
    const WMWindowState *st) const
{
  return (type && (type != atoms_._NET_WM_WINDOW_TYPE_NORMAL || (st && st->can_close && st->focus_on_map))) ||
      window_decorated(connection, w);
}

bool XWaylandWM::window_decorated(xcb_connection_t *connection, xcb_window_t window) const
{
  xcb_get_property_reply_t *motif = xcb_get_property_reply(connection,
      xcb_get_property(connection, false, window, atoms_.motif_hints, atoms_.motif_hints, 0, 5), NULL);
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
  const uint32_t mask = XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
      XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
      XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE;
  xcb_xfixes_select_selection_input(connection_, root_, atoms_.XdndSelection, mask);
  xcb_xfixes_select_selection_input(connection_, root_, atoms_.clipboard, mask);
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
    else if (se->selection == atoms_.clipboard)
    {
      if (se->owner == support_win_) g_atomic_int_set(&clipboard_time_, se->selection_timestamp);
      else if (!se->owner && clipboard_has_text_) offer_clipboard(true, true);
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

static void selection_notify(xcb_connection_t *connection, const xcb_selection_request_event_t &request,
    xcb_atom_t property)
{
  xcb_selection_notify_event_t reply = {};
  reply.response_type = XCB_SELECTION_NOTIFY;
  reply.requestor = request.requestor;
  reply.selection = request.selection;
  reply.target = request.target;
  reply.time = request.time;
  reply.property = property;
  xcb_raw_generic_event_t event = {};
  memcpy(&event, &reply, sizeof(reply));
  xcb_send_event(connection, false, request.requestor, 0, (const char *)&event);
}

void XWaylandWM::offer_clipboard(bool text, bool reclaim)
{
  if (!text && !clipboard_has_text_) return;
  GMainContext *context = swell_wayland_clipboard_context();
  if (!context) return;
  if (!clipboard_connection_)
  {
    xcb_connection_t *conn = xcb_connect(display_name(), NULL);
    if (xcb_connection_has_error(conn))
    {
      xcb_disconnect(conn);
      return;
    }
    clipboard_connection_ = conn;
    g_source_unref(watch_xcb_connection(conn, support_win_, context));
  }
  clipboard_has_text_ = text;
  xcb_connection_t *conn = clipboard_connection_;
  if (text && !reclaim)
    xcb_set_selection_owner(conn, support_win_, atoms_.clipboard, XCB_CURRENT_TIME);
  else
  {
    xcb_grab_server(conn);
    auto *owner = xcb_get_selection_owner_reply(conn, xcb_get_selection_owner(conn, atoms_.clipboard), NULL);
    if (owner && owner->owner == (reclaim ? XCB_NONE : support_win_))
      xcb_set_selection_owner(conn, text ? support_win_ : XCB_NONE, atoms_.clipboard, XCB_CURRENT_TIME);
    free(owner);
    xcb_ungrab_server(conn);
  }
  xcb_flush(conn);
  g_main_context_wakeup(context);
}

void xw_bridge_offer_clipboard(bool text)
{
  if (g_wm) g_wm->offer_clipboard(text);
}

void XWaylandWM::clipboard_request(const xcb_selection_request_event_t &request)
{
  xcb_atom_t property = request.property ? request.property : request.target;
  if (request.target == atoms_.targets)
  {
    const xcb_atom_t targets[] = {atoms_.targets, atoms_.timestamp, atoms_.UTF8_STRING, atoms_.utf8,
        atoms_.plain, atoms_.text, XCB_ATOM_STRING};
    xcb_change_property(clipboard_connection_, XCB_PROP_MODE_REPLACE, request.requestor, property,
        XCB_ATOM_ATOM, 32, sizeof(targets) / sizeof(targets[0]), targets);
  }
  else if (request.target == atoms_.timestamp)
  {
    const xcb_timestamp_t time = g_atomic_int_get(&clipboard_time_);
    xcb_change_property(clipboard_connection_, XCB_PROP_MODE_REPLACE, request.requestor, property,
        XCB_ATOM_INTEGER, 32, 1, &time);
  }
  else if (request.target == atoms_.UTF8_STRING || request.target == atoms_.utf8 ||
      request.target == atoms_.plain || request.target == atoms_.text || request.target == XCB_ATOM_STRING)
  {
    swell_wayland_read_clipboard_text(clipboard_text, new xcb_selection_request_event_t(request));
    return;
  }
  else property = XCB_NONE;
  selection_notify(clipboard_connection_, request, property);
}

void XWaylandWM::clipboard_text(void *data, const char *text, size_t size)
{
  const auto *request = (xcb_selection_request_event_t *)data;
  xcb_connection_t *conn = g_wm->clipboard_connection_;
  xcb_atom_t type = request->target, property = XCB_NONE;
  char *latin1 = NULL;
  if (type == g_wm->atoms_.text) type = g_wm->atoms_.UTF8_STRING;
  if (type == XCB_ATOM_STRING && text)
    text = latin1 = g_convert(text, size, "ISO-8859-1", "UTF-8", NULL, &size, NULL);
  if (text)
  {
    property = request->property ? request->property : request->target;
    const size_t limit = (xcb_get_maximum_request_length(conn) - 7) * (size_t)4;
    uint8_t mode = XCB_PROP_MODE_REPLACE;
    do
    {
      const size_t n = wdl_min(size, limit);
      xcb_generic_error_t *error = xcb_request_check(conn,
          xcb_change_property_checked(conn, mode, request->requestor, property, type, 8, n, text));
      if (error)
      {
        free(error);
        property = XCB_NONE;
        break;
      }
      text += n;
      size -= n;
      mode = XCB_PROP_MODE_APPEND;
    } while (size);
  }
  g_free(latin1);
  selection_notify(conn, *request, property);
  xcb_flush(conn);
  delete request;
}

bool XWaylandWM::drop_handle_event(xcb_generic_event_t *ev)
{
  if (!drop_source_) return false;
  const uint8_t type = ev->response_type & 0x7f;
  if (type == XCB_SELECTION_REQUEST)
  {
    const auto *request = (xcb_selection_request_event_t *)ev;
    if (request->owner != drop_source_ || request->selection != atoms_.XdndSelection) return false;
    xcb_atom_t property = request->property ? request->property : request->target;
    if (request->target == atoms_.uri_list)
    {
      xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, request->requestor, property,
          atoms_.uri_list, 8, drop_uris_.GetLength(), drop_uris_.Get());
    }
    else if (request->target == atoms_.targets)
    {
      const xcb_atom_t targets[] = {atoms_.targets, atoms_.uri_list};
      xcb_change_property(connection_, XCB_PROP_MODE_REPLACE, request->requestor, property,
          XCB_ATOM_ATOM, 32, 2, targets);
    }
    else property = XCB_NONE;
    selection_notify(connection_, *request, property);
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

static void xw_size(HWND hwnd);

struct MenuEditor
{
  cairo_rectangle_int_t monitor = {};
  PopupParent parent;
  xcb_window_t frame = 0, container = 0, plugin = 0, gui = 0;
  gint *dialogs = NULL;
  RECT clip = {};
};

struct Capture
{
  xcb_connection_t *connection = NULL;
  xcb_window_t frame_win = 0, parent_win = 0, plugin_win = 0, gui_win = 0;
  uint32_t sequence = 0;
  SWELL_WaylandView *view = NULL;
  HWND hwnd = NULL;
  MenuEditor worker_editor;
  gint worker_dialogs = 0;
  int source_x = 0, source_y = 0;
  uint32_t view_buttons = 0;
  POINT press_position = {};
  xcb_window_t press_window = XCB_NONE;
  bool monitor_pending = false;
};

struct XWaylandBridge
{
  wl_subsurface *direct = NULL;
  uint32_t surface_id = 0;
  xcb_connection_t *connection = NULL;
  xcb_window_t parent = 0, frame = 0;
  cairo_rectangle_int_t monitor_bounds = {};
  POINT origin = {};
  Capture *cap = NULL;
  GSource *event_source = NULL;
  SWELL_WaylandView *view = NULL;
  HWND host = NULL;
  RECT clip = {};
  bool placed = false, external_gl = false;
  int width = 0, height = 0;
};

static WDL_KeyedArray<xcb_window_t, Capture *> g_captures;
static WDL_KeyedArray<HWND, XWaylandBridge *> g_bridges;
static Capture *g_active_capture = NULL;
static int g_damage_event_base = -1, g_cursor_event_base = -1, g_randr_event = -1;

static xcb_connection_t *wm_connection()
{
  return g_wm ? g_wm->connection() : NULL;
}

static const char *cursor_font_name(
    xcb_connection_t *connection, const xcb_xfixes_get_cursor_image_and_name_reply_t *image)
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
  static const bool initialized = [connection]()
  {
    const xcb_font_t font = xcb_generate_id(connection);
    xcb_generic_error_t *error =
        xcb_request_check(connection, xcb_open_font_checked(connection, font, 6, "cursor"));
    if (error)
    {
      free(error);
      return false;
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
    return true;
  }();
  if (!initialized) return NULL;
  for (const auto &shape : shapes)
    if (shape.pixels.GetSize() && image->width == shape.width && image->height == shape.height &&
        image->xhot == shape.xhot && image->yhot == shape.yhot &&
        !memcmp(xcb_xfixes_get_cursor_image_and_name_cursor_image(image), shape.pixels.Get(),
            shape.pixels.GetSize() * sizeof(uint32_t)))
      return shape.name;
  return NULL;
}

static xcb_xfixes_get_cursor_image_and_name_reply_t *read_cursor(
    xcb_connection_t *connection, WDL_FastString &name)
{
  auto *image = xcb_xfixes_get_cursor_image_and_name_reply(
      connection, xcb_xfixes_get_cursor_image_and_name(connection), NULL);
  if (image)
  {
    name.SetRaw(xcb_xfixes_get_cursor_image_and_name_name(image), image->nbytes);
    if (!name.GetLength())
      if (const char *standard = cursor_font_name(connection, image)) name.Set(standard);
  }
  return image;
}

static void update_view_cursor(SWELL_WaylandView *view)
{
  if (g_cursor_event_base < 0 || !swell_wayland_view_has_pointer(view)) return;
  WDL_FastString name;
  auto *image = read_cursor(wm_connection(), name);
  if (!image) return;
  swell_wayland_view_set_cursor(view, name.Get(), xcb_xfixes_get_cursor_image_and_name_cursor_image(image),
      image->width, image->height, image->xhot, image->yhot);
  free(image);
}

static void update_worker_editor(Capture *c);
static void forget_worker_editor(Capture *c);
static gint menu_owner, dialog_count;

void swell_xwl_enter_editor(uint32_t window)
{
  xcb_connection_t *connection = wm_connection();
  if (connection && !g_atomic_int_get(&menu_owner) && !g_atomic_int_get(&dialog_count))
  {
    swell_xcb_raise(connection, window);
    swell_xcb_sync(connection);
  }
}

static bool worker_has_window(Capture *c)
{
  return (c->plugin_win && (xcb_window_t)g_atomic_int_get(&menu_owner) == c->plugin_win) ||
      g_atomic_int_get(&c->worker_dialogs);
}

static void set_active_capture(Capture *c)
{
  g_active_capture = c;
  if (c) update_worker_editor(c);
  if (g_wm) g_wm->set_active_window(c ? (c->gui_win ? c->gui_win : c->plugin_win) : XCB_NONE);
}

static Capture *capture_for_hwnd(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  return bridge ? bridge->cap : NULL;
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

static void send_button_releases(xcb_connection_t *connection, uint32_t buttons)
{
  for (int button = 1; button < 32; ++button)
    if (buttons & (1u << button)) fake_button(connection, button, false);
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
  c->gui_win = gui ? gui : c->plugin_win;
}

static Capture *find_capture(xcb_window_t window)
{
  if (!window) return NULL;
  if (Capture *c = g_captures.Get(window)) return c;
  for (const auto &kv : g_captures)
    if (kv.val->frame_win == window || kv.val->plugin_win == window || kv.val->gui_win == window)
      return kv.val;
  return NULL;
}

static void raise_window(xcb_window_t window)
{
  if (g_atomic_int_get(&menu_owner)) return;
  for (const auto &kv : g_captures)
    if (kv.val->frame_win == window && g_atomic_int_get(&kv.val->worker_dialogs)) return;
  swell_xcb_raise(wm_connection(), window);
}

static void forward_motion(Capture *c, int x, int y, int state)
{
  raise_window(c->frame_win);
  int rx = 0, ry = 0;
  swell_xcb_translate(wm_connection(), c->plugin_win, swell_xcb_screen(c->connection)->root, x, y, &rx, &ry);
  fake_motion(c->connection, rx, ry, state);
}

bool xw_bridge_has_modal()
{
  return g_atomic_int_get(&dialog_count) != 0;
}

static xcb_window_t input_focus(xcb_connection_t *connection)
{
  xcb_get_input_focus_reply_t *reply =
      xcb_get_input_focus_reply(connection, xcb_get_input_focus(connection), NULL);
  const xcb_window_t focus = reply ? reply->focus : XCB_NONE;
  free(reply);
  return focus;
}

static xcb_window_t window_parent(xcb_connection_t *connection, xcb_window_t window)
{
  xcb_query_tree_reply_t *tree =
      xcb_query_tree_reply(connection, xcb_query_tree(connection, window), NULL);
  const xcb_window_t parent = tree ? tree->parent : XCB_NONE;
  free(tree);
  return parent;
}

static xcb_window_t input_focus_in(xcb_connection_t *connection, xcb_window_t parent)
{
  const xcb_window_t focus = input_focus(connection);
  xcb_window_t window = focus;
  for (int depth = 0; window > XCB_INPUT_FOCUS_POINTER_ROOT && depth < 64; ++depth)
  {
    if (window == parent) return focus;
    window = window_parent(connection, window);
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
  const int mapped = g_wm->xembed_mapped(c->connection, c->plugin_win);
  if (mapped < 0) return;
  if (mapped)
    xcb_map_window(c->connection, c->plugin_win);
  else
    xcb_unmap_window(c->connection, c->plugin_win);
  xcb_flush(c->connection);
}

static Capture *setup_capture(XWaylandBridge *bridge, xcb_window_t plugin_win, HWND hwnd)
{
  const uint32_t events =
      XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE;
  xcb_void_cookie_t subscription =
      xcb_change_window_attributes_checked(wm_connection(), plugin_win, XCB_CW_EVENT_MASK, &events);
  xcb_query_tree_reply_t *tree =
      xcb_query_tree_reply(wm_connection(), xcb_query_tree(wm_connection(), plugin_win), NULL);
  xcb_generic_error_t *error = xcb_request_check(wm_connection(), subscription);
  const bool valid = tree && tree->parent == bridge->parent && !error;
  free(tree);
  free(error);
  if (!valid) return NULL;

  Capture *c = new Capture();
  xcb_connection_t *connection = bridge->connection;
  c->connection = connection;
  c->frame_win = bridge->frame;
  c->parent_win = bridge->parent;
  c->plugin_win = plugin_win;
  c->sequence = subscription.sequence;
  c->hwnd = hwnd;

  xcb_xfixes_change_save_set(connection, XCB_SET_MODE_INSERT, XCB_XFIXES_SAVE_SET_TARGET_ROOT,
      XCB_XFIXES_SAVE_SET_MAPPING_UNMAP, plugin_win);

  xcb_map_window(connection, plugin_win);

  g_captures.Insert(c->parent_win, c);
  return c;
}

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

static bool direct_input(Capture *c)
{
  XWaylandBridge *bridge = g_bridges.Get(c->hwnd);
  return bridge && bridge->direct && bridge->view == c->view;
}

static void set_editor_buttons(Capture *c, uint32_t buttons)
{
  if ((buttons == 0) != (c->view_buttons == 0))
  {
    const uint32_t mask = buttons ? XCB_EVENT_MASK_BUTTON_MOTION | XCB_EVENT_MASK_BUTTON_RELEASE :
        direct_input(c) ? XCB_EVENT_MASK_BUTTON_RELEASE : 0;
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

bool xw_bridge_mouse(HWND hwnd, UINT msg, int x, int y, int wheel, unsigned state)
{
  Capture *c = capture_for_hwnd(hwnd);
  if (!c || !c->connection) return false;
  if (c->monitor_pending) xw_bridge_update_monitor(c->hwnd);
  x += c->source_x;
  y += c->source_y;
  if (msg == SWELL_WAYLAND_MOUSE_LEAVE) return true;
  if (msg == WM_MOUSEMOVE && g_wm && g_wm->dnd_has_pending())
  {
    char path[8192];
    g_wm->dnd_take_pending_path(path, sizeof(path));
    if (path[0])
    {
      const xcb_window_t parent = c->parent_win;
      const char *list[] = {path};
      set_editor_buttons(c, 0);
      SWELL_InitiateDragDropOfFileList(c->hwnd, NULL, list, 1, NULL);
      if (find_capture(parent) != c) return true;
      g_wm->dnd_release_source_button(c->connection);
    }
  }
  bool pressed = false;
  const int button = mouse_button(msg, pressed);
  if (button && pressed)
  {
    if (xw_bridge_has_modal()) return true;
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
  const bool direct = direct_input(c);
  if (!direct && (!button || pressed)) forward_motion(c, x, y, state);
  if (button)
  {
    if (!direct) fake_button(c->connection, button, pressed);
    set_editor_buttons(c, pressed ? c->view_buttons | (1u << button) : c->view_buttons & ~(1u << button));
  }
  else if (!direct && (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL))
    send_scroll(c->connection, msg == WM_MOUSEHWHEEL ? wheel / 120 : 0, msg == WM_MOUSEWHEEL ? -wheel / 120 : 0);
  if (!direct || button) xcb_flush(c->connection);
  if (msg == SWELL_WAYLAND_MOUSE_ENTER) update_view_cursor(c->view);
  return true;
}

static HWND capture_toplevel(const Capture *c)
{
  HWND h = c->hwnd;
  while (h && h->m_parent) h = h->m_parent;
  return h;
}

void xw_bridge_focus(HWND hwnd, bool active)
{
  Capture *c = capture_for_hwnd(hwnd);
  if (!c) return;
  if (active)
  {
    if (g_active_capture && g_active_capture != c &&
        (worker_has_window(g_active_capture) ||
            (capture_toplevel(g_active_capture) == capture_toplevel(c) && GetFocus() != c->hwnd)))
      return;
    set_active_capture(c);
    raise_window(c->frame_win);
    xcb_flush(wm_connection());
  }
  else if (g_active_capture == c && !worker_has_window(c))
  {
    set_active_capture(NULL);
  }
}

static void cleanup_capture(Capture *c)
{
  if (!c) return;
  forget_worker_editor(c);
  send_button_releases(c->connection, c->view_buttons);
  if (c->view_buttons)
  {
    set_editor_buttons(c, 0);
    xcb_flush(c->connection);
    swell_wayland_view_cancel_input(c->view);
  }
  if (g_active_capture == c) set_active_capture(NULL);
  g_captures.Delete(c->parent_win);
  delete c;
}

static cairo_rectangle_int_t capture_monitor(const XWaylandBridge *bridge)
{
  RECT r = {};
  const char *name = bridge->view ? swell_wayland_view_output(bridge->view, &r) : NULL;
  int width = r.right - r.left, height = r.bottom - r.top;
  xcb_connection_t *connection = bridge->connection;
  xcb_atom_t wanted = XCB_NONE;
  xcb_intern_atom_cookie_t atom = {};
  const bool lookup = name && *name;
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
      break;
    }
    const int distance = abs(candidate.width - width) + abs(candidate.height - height);
    if (best < 0 || distance < best)
    {
      best = distance;
      selected = candidate;
    }
  }
  free(reply);
  return selected;
}

static void modal_request_close(xcb_connection_t *connection, xcb_window_t window)
{
  xcb_client_message_event_t event = {};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.window = window;
  event.type = g_wm->atoms().WM_PROTOCOLS;
  event.format = 32;
  event.data.data32[0] = g_wm->atoms().WM_DELETE_WINDOW;
  event.data.data32[1] = XCB_CURRENT_TIME;
  xcb_send_event(connection, false, window, XCB_EVENT_MASK_NO_EVENT, (const char *)&event);
  xcb_flush(connection);
}

static uint32_t resize_x_window(xcb_connection_t *connection, xcb_window_t window, int width, int height)
{
  const uint32_t size[] = {(uint32_t)width, (uint32_t)height};
  const auto cookie = xcb_configure_window(connection, window, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
  xcb_flush(connection);
  return cookie.sequence;
}

static void read_modal_title(xcb_connection_t *connection, xcb_window_t window, WDL_FastString &result)
{
  const xcb_atom_t atoms[] = {g_wm->atoms()._NET_WM_NAME, XCB_ATOM_WM_NAME};
  for (xcb_atom_t atom : atoms)
  {
    xcb_get_property_reply_t *reply = xcb_get_property_reply(connection,
        xcb_get_property(connection, false, window, atom, XCB_ATOM_ANY, 0, 1024), NULL);
    if (reply && reply->format == 8 && reply->type != XCB_ATOM_NONE)
    {
      const char *value = (const char *)xcb_get_property_value(reply);
      const int length = xcb_get_property_value_length(reply);
      char *title = reply->type == XCB_ATOM_STRING
                        ? g_convert(value, length, "UTF-8", "ISO-8859-1", NULL, NULL, NULL)
                        : g_utf8_make_valid(value, length);
      result.Set(title);
      g_free(title);
      free(reply);
      return;
    }
    free(reply);
  }
}

static RECT window_size_limits(xcb_connection_t *connection, xcb_window_t window)
{
  xcb_size_hints_t hints = {};
  xcb_icccm_get_wm_normal_hints_reply(connection, xcb_icccm_get_wm_normal_hints(connection, window), &hints, NULL);
  RECT limits = {};
  if (hints.flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE)
  {
    limits.left = max(0, hints.min_width);
    limits.top = max(0, hints.min_height);
  }
  if (hints.flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE)
  {
    if (hints.max_width > 0) limits.right = max(limits.left, hints.max_width);
    if (hints.max_height > 0) limits.bottom = max(limits.top, hints.max_height);
  }
  return limits;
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

struct MenuWorker
{
  wl_display *display;
  enum Action { UPDATE, DIALOG, POPUP, XEMBED, DISMISS, CLOSE };
  struct Command
  {
    MenuEditor editor;
    Action action;
    xcb_window_t window;
  };
  GThread *thread = NULL;
  guint watch = 0;
  int sockets[2] = {-1, -1};
  WDL_IntKeyedArray<MenuEditor> editors;
  xcb_connection_t *connection = NULL;
  wl_event_queue *queue = NULL;
  wl_registry *registry = NULL;
  wl_compositor *compositor = NULL;
  wl_shm *shm = NULL;
  xdg_wm_base *shell = NULL;
  wp_viewporter *viewporter = NULL;
  xdg_wm_dialog_v1 *dialogs = NULL;
  bool kwin = false;
  wl_seat *seat = NULL;
  uint32_t seat_name = 0;
  wl_region *empty_input = NULL;

  wl_display *decor_display = NULL;
  wl_compositor *decor_compositor = NULL;
  wl_shm *decor_shm = NULL;
  libdecor *decor = NULL;
  bool init_decor();
  void close_decor();

  struct ShellSurface
  {
    PopupParent anchor;
    wl_surface *content = NULL;
    libdecor_frame *frame = NULL;
    xdg_dialog_v1 *dialog = NULL;
    wp_viewport *viewport = NULL;
    wl_shm *shm = NULL;
    int width = 0, height = 0;
    POINT buffer_size = {};
    wl_buffer *blank = NULL;
    bool configured = false, active = false;

    void commit(libdecor_configuration *configuration = NULL)
    {
      if (!configured)
      {
        if (!frame) wl_surface_commit(anchor.surface);
        return;
      }
      if (frame)
      {
        libdecor_state *state = libdecor_state_new(width, height);
        if (!state) return;
        libdecor_frame_commit(frame, state, configuration);
        libdecor_state_free(state);
      }
      if (!frame || buffer_size.x) commit_buffer();
    }

    void commit_buffer()
    {
      if (viewport) wp_viewport_set_destination(viewport, width, height);
      swell_wayland_commit_blank(shm, content ? content : anchor.surface,
          viewport ? 1 : width, viewport ? 1 : height, buffer_size, frame ? NULL : &blank);
    }

    static void configure(void *data, xdg_surface *xdg, uint32_t serial)
    {
      auto *worker = (MenuWorker *)data;
      if (worker->position_requested != worker->position_received) return;
      ShellSurface &s = worker->menu;
      xdg_surface_set_window_geometry(xdg, 0, 0, s.width, s.height);
      xdg_surface_ack_configure(xdg, serial);
      worker->place_menu();
      s.configured = true;
      s.commit();
    }

    bool create(MenuWorker &worker)
    {
      shm = worker.shm;
      anchor.surface = wl_compositor_create_surface(worker.compositor);
      anchor.editor = anchor.surface;
      if (anchor.surface) anchor.role = xdg_wm_base_get_xdg_surface(worker.shell, anchor.surface);
      if (!anchor.role) return false;
      static const xdg_surface_listener listener = {configure};
      xdg_surface_add_listener(anchor.role, &listener, &worker);
      if (worker.viewporter) viewport = wp_viewporter_get_viewport(worker.viewporter, anchor.surface);
      wl_surface_set_input_region(anchor.surface, worker.empty_input);
      return true;
    }

    void destroy()
    {
      swell_xwl_forget_press(anchor.surface);
      if (blank) wl_buffer_destroy(blank);
      if (viewport) wp_viewport_destroy(viewport);
      if (dialog) xdg_dialog_v1_destroy(dialog);
      if (frame) libdecor_frame_unref(frame);
      if (content) wl_surface_destroy(content);
      else
      {
        if (anchor.role) xdg_surface_destroy(anchor.role);
        if (anchor.surface) wl_surface_destroy(anchor.surface);
      }
      *this = {};
    }
  };
  ShellSurface menu;
  PopupParent menu_parent;
  xdg_popup *popup = NULL;
  uint32_t grab_serial = 0;
  uint32_t position_requested = 0, position_received = 0;
  RECT menu_bounds = {};
  POINT origin = {}, menu_pos = {};
  POINT popup_offset(const RECT &canvas, int index, bool shadow) const;
  void place_menu();
  void attach_windows();
  bool init_shell();
  void dispatch_events();
  bool show_menu(const PopupParent &, const RECT &);
  void hide_menu();
  static void global(void *, wl_registry *, uint32_t, const char *, uint32_t);
  static void global_removed(void *, wl_registry *, uint32_t);
  static void popup_configure(void *, xdg_popup *, int32_t, int32_t, int32_t, int32_t);
  static void popup_done(void *, xdg_popup *);
  static void repositioned(void *data, xdg_popup *, uint32_t token)
  {
    ((MenuWorker *)data)->position_received = token;
  }

  WDL_IntKeyedArray<uint32_t> surface_ids;
  int shape_event = -1;
  struct Window
  {
    MenuWorker &worker;
    xcb_window_t x11_win, plugin, frame = XCB_NONE;
    xcb_visualid_t visual;
    xcb_render_picture_t source, dest;
    xcb_damage_damage_t damage;
    wl_subsurface *child = NULL;
    ShellSurface *shell;
    POINT position = {};
    bool xembed = false, fullscreen = false, fixed_size = false;
    uint32_t resize_sequence = 0;
    int x = 0, y = 0, width = 0, height = 0, border = 0;
    RECT input = {};
    POINT offset = {};
    bool visible = false, empty_shape = false, tooltip = false;
    RECT bounds() const { return {x, y, x + outer_width(), y + outer_height()}; }
    bool is_menu() const { return visible && input.right > input.left; }
    template <class Geometry> bool set_geometry(const Geometry &g)
    {
      const bool resized = width != g.width || height != g.height || border != g.border_width;
      x = g.x;
      y = g.y;
      width = g.width;
      height = g.height;
      border = g.border_width;
      return resized;
    }
    Window(MenuWorker &w, xcb_window_t window, xcb_window_t owner, xcb_visualid_t v, const xcb_get_geometry_reply_t &g)
        : worker(w), x11_win(window), plugin(owner), visual(v), shell(&w.menu)
    {
      set_geometry(g);
    }
    ~Window();
    void attach();
    void update_input();
    bool create_toplevel(const PopupParent &);
    void update_decorations();
    void update_size();
    void update_properties();
    static void frame_configure(libdecor_frame *, libdecor_configuration *, void *);
    static void frame_commit(libdecor_frame *, void *);
    static void frame_close(libdecor_frame *, void *);
    static void frame_dismiss(libdecor_frame *, const char *, void *data) { ((Window *)data)->worker.dismiss(); }
    int outer_width() const { return width + 2 * border; }
    int outer_height() const { return height + 2 * border; }
  };
  WDL_PtrList_DeleteOnDestroy<Window> popups, toplevels;
  static Window *find_xwindow(WDL_PtrList<Window> &windows, xcb_window_t id)
  {
    for (Window *w : windows)
      if (w->x11_win == id) return w;
    return NULL;
  }
  Window *find(xcb_window_t window, wl_surface *surface = NULL)
  {
    if (surface && surface == menu.anchor.surface) return popups.Get(0);
    for (Window *w : toplevels)
      if (w->x11_win == window || (surface && w->shell->anchor.surface == surface)) return w;
    return find_xwindow(popups, window);
  }
  Window *menu_dialog = NULL;
  bool create_frame(Window &w);
  bool configure_frame(Window &w, bool resized, bool shaped = false);
  void copy_shape(Window &w, bool redraw = true);

  explicit MenuWorker(wl_display *d) : display(d), connection(xcb_connect(XWaylandWM::display_name(), NULL)) {}
  ~MenuWorker()
  {
    xcb_render_util_disconnect(connection);
    xcb_disconnect(connection);
  }
  void destroy_shell();
  const MenuEditor *find_editor(xcb_window_t window, xcb_window_t owner, xcb_window_t host,
      uint32_t helper_pid, Window *&dialog);
  bool add(xcb_window_t w, xcb_window_t host = XCB_NONE, Action action = POPUP);
  void remove(Window *w);
  void clear_popups();
  void layout();
  void event(xcb_generic_event_t *e);
  int dispatch();
  bool request(Action action, xcb_window_t window = XCB_NONE, const MenuEditor &editor = {});
  static gpointer run(gpointer data);
  void release_root();
  void dismiss();
  void close_windows(xcb_window_t plugin = XCB_NONE, bool remove_views = false);
};

void MenuWorker::global(void *p, wl_registry *reg, uint32_t id, const char *iface, uint32_t version)
{
  auto *s = (MenuWorker *)p;
  if (!strcmp(iface, wl_compositor_interface.name) && version >= 4)
    s->compositor = (wl_compositor *)wl_registry_bind(reg, id, &wl_compositor_interface, 4);
  else if (!strcmp(iface, wl_shm_interface.name))
    s->shm = (wl_shm *)wl_registry_bind(reg, id, &wl_shm_interface, 1);
  else if (!s->seat && !strcmp(iface, wl_seat_interface.name) && version >= 3)
  {
    s->seat = (wl_seat *)wl_registry_bind(reg, id, &wl_seat_interface, wdl_min(version, 5u));
    s->seat_name = id;
  }
  else if (!strcmp(iface, wp_viewporter_interface.name))
    s->viewporter = (wp_viewporter *)wl_registry_bind(reg, id, &wp_viewporter_interface, 1);
  else if (!strcmp(iface, xdg_wm_dialog_v1_interface.name))
    s->dialogs = (xdg_wm_dialog_v1 *)wl_registry_bind(reg, id, &xdg_wm_dialog_v1_interface, 1);
  else if (!strcmp(iface, "kde_output_management_v2"))
    s->kwin = true;
}
void MenuWorker::global_removed(void *p, wl_registry *, uint32_t id)
{
  auto *s = (MenuWorker *)p;
  if (s->seat && id == s->seat_name)
  {
    swell_wayland_release_seat(s->seat);
    s->seat = NULL;
    if (s->popup) s->dismiss();
  }
}

bool MenuWorker::init_shell()
{
  queue = wl_display_create_queue(display);
  if (!queue) return false;
  wl_display *wrapper = (wl_display *)swell_wayland_queue_wrapper(display, queue);
  if (!wrapper) return false;
  shell = swell_xwl_set_menu_queue(queue, sockets[0]);
  registry = wl_display_get_registry(wrapper);
  wl_proxy_wrapper_destroy(wrapper);
  if (!registry) return false;
  static const wl_registry_listener listener = {global, global_removed};
  wl_registry_add_listener(registry, &listener, this);
  if (wl_display_roundtrip_queue(display, queue) < 0 || !compositor || !shell || !shm) return false;
  empty_input = wl_compositor_create_region(compositor);
  return empty_input != NULL;
}

void MenuWorker::destroy_shell()
{
  if (empty_input) wl_region_destroy(empty_input);
  if (seat) swell_wayland_release_seat(seat);
  if (dialogs) xdg_wm_dialog_v1_destroy(dialogs);
  if (viewporter) wp_viewporter_destroy(viewporter);
  if (shell) wl_proxy_wrapper_destroy(shell);
  if (shm) wl_shm_destroy(shm);
  if (compositor) wl_compositor_destroy(compositor);
  if (registry) wl_registry_destroy(registry);
  swell_xwl_set_menu_queue(NULL, -1);
  if (queue) wl_event_queue_destroy(queue);
}

static void dialog_decor_error(libdecor *, libdecor_error, const char *message)
{
  fprintf(stderr, "SWELL: %s\n", message);
}

bool MenuWorker::init_decor()
{
  if (decor) return true;
  static libdecor_interface interface = { dialog_decor_error };
  decor_display = swell_xwl_dialog_display(display, decor_compositor, decor_shm);
  if (decor_compositor && decor_shm && (decor = libdecor_new(decor_display, &interface)) &&
      wl_display_roundtrip(decor_display) >= 0)
    return true;
  close_decor();
  return false;
}

void MenuWorker::close_decor()
{
  if (decor) libdecor_unref(decor);
  if (decor_shm) wl_shm_destroy(decor_shm);
  if (decor_compositor) wl_compositor_destroy(decor_compositor);
  if (decor_display) swell_xwl_close_dialog_display();
  decor = NULL;
  decor_shm = NULL;
  decor_compositor = NULL;
  decor_display = NULL;
}

void MenuWorker::dispatch_events()
{
  pollfd fds[] = {{sockets[1], POLLIN, 0}, {xcb_get_file_descriptor(connection), POLLIN, 0},
      {wl_display_get_fd(display), 0, 0}, {-1, POLLIN, 0}};
  for (;;)
  {
    if (wl_display_dispatch_queue_pending(display, queue) < 0) return;
    if (decor && !toplevels.GetSize()) close_decor();
    if (decor)
    {
      const int res = libdecor_dispatch(decor, 0);
      if (res < 0 && res != -EINTR) return;
    }
    const int processed = dispatch();
    if (processed < 0) return;
    fds[2].events = 0;
    fds[3] = {decor ? libdecor_get_fd(decor) : -1, POLLIN, 0};
    if (!swell_wayland_flush(display, fds[2]) || (decor && !swell_wayland_flush(decor_display, fds[3]))) return;
    if (processed) continue;
    int n;
    do n = poll(fds, 4, -1); while (n < 0 && errno == EINTR);
    if (n < 0) return;
    for (const auto &fd : fds)
      if (fd.revents & (POLLERR | POLLHUP | POLLNVAL)) return;
  }
}

void MenuWorker::popup_configure(void *data, xdg_popup *, int32_t x, int32_t y, int32_t width, int32_t height)
{
  auto *worker = (MenuWorker *)data;
  worker->menu.width = width;
  worker->menu.height = height;
  worker->menu_pos = {x, y};
}

void MenuWorker::popup_done(void *data, xdg_popup *)
{
  ((MenuWorker *)data)->dismiss();
}

bool MenuWorker::show_menu(const PopupParent &parent, const RECT &bounds)
{
  if (!parent.role || parent.scale <= 0 || bounds.left >= bounds.right || bounds.top >= bounds.bottom) return false;
  if (popup && menu_parent.role == parent.role && menu_parent.x == parent.x && menu_parent.y == parent.y &&
      menu_parent.scale == parent.scale && !memcmp(&menu_bounds, &bounds, sizeof(bounds))) return true;
  if (!popup || menu_parent.role != parent.role || xdg_popup_get_version(popup) < 3)
  {
    const bool replacing = popup && menu_parent.role == parent.role && menu_parent.seat == parent.seat;
    uint32_t serial = 0;
    wl_surface *pressed = swell_xwl_last_press(parent.seat, &serial);
    if (pressed == parent.editor || (replacing && pressed == menu.anchor.surface)) grab_serial = serial;
    else if (!replacing) grab_serial = 0;
    if (popup) hide_menu();
  }
  menu_bounds = bounds;
  menu_parent = parent;
  menu.anchor.scale = parent.scale;
  xdg_positioner *pos = xdg_wm_base_create_positioner(shell);
  if (!pos) return false;
  const auto size = kwin && parent.scale > SWELL_WAYLAND_SCALE_ONE ? min_logical_size : ceil_scale;
  xdg_positioner_set_size(pos, size(bounds.right - bounds.left, parent.scale),
      size(bounds.bottom - bounds.top, parent.scale));
  xdg_positioner_set_anchor_rect(pos, parent.x, parent.y, 1, 1);
  xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
  xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
  xdg_positioner_set_offset(pos, floor_scale(bounds.left, parent.scale), floor_scale(bounds.top, parent.scale));
  xdg_positioner_set_constraint_adjustment(pos, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
      XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X |
      XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y);
  menu.configured = false;
  if (popup)
    xdg_popup_reposition(popup, pos, ++position_requested);
  else if (menu.create(*this))
  {
    popup = xdg_surface_get_popup(menu.anchor.role, parent.role, pos);
    if (popup)
    {
      static const xdg_popup_listener listener = {popup_configure, popup_done, repositioned};
      xdg_popup_add_listener(popup, &listener, this);
      if (g_atomic_int_get(&menu_owner))
      {
        const bool grab = grab_serial && seat && parent.seat == seat_name;
        if (grab) xdg_popup_grab(popup, seat, grab_serial);
        swell_wayland_set_menu_input_parent(display, parent.surface, grab);
      }
    }
  }
  xdg_positioner_destroy(pos);
  if (!popup) hide_menu();
  return popup != NULL;
}

void MenuWorker::hide_menu()
{
  for (Window *p : popups) swell_xwl_detach(p->child);
  if (popup)
  {
    if (g_atomic_int_get(&menu_owner)) swell_wayland_set_menu_input_parent(display, NULL, false);
    xdg_popup_destroy(popup);
    popup = NULL;
    position_received = position_requested;
  }
  menu.destroy();
}

void MenuWorker::copy_shape(Window &w, bool redraw)
{
  xcb_connection_t *c = connection;
  const xcb_rectangle_t rect = {0, 0, (uint16_t)w.outer_width(), (uint16_t)w.outer_height()};
  xcb_shape_rectangles(c, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED,
      w.frame, 0, 0, 1, &rect);
  xcb_shape_combine(c, XCB_SHAPE_SO_INTERSECT, XCB_SHAPE_SK_INPUT, XCB_SHAPE_SK_BOUNDING,
      w.frame, w.border, w.border, w.x11_win);
  xcb_shape_combine(c, XCB_SHAPE_SO_INTERSECT, XCB_SHAPE_SK_INPUT, XCB_SHAPE_SK_INPUT,
      w.frame, w.border, w.border, w.x11_win);
  if (!redraw) return;
  const xcb_xfixes_region_t bounds = xcb_generate_id(c);
  xcb_xfixes_create_region_from_window(c, bounds, w.x11_win, XCB_SHAPE_SK_BOUNDING);
  xcb_xfixes_set_picture_clip_region(c, w.dest, bounds, w.border, w.border);
  xcb_xfixes_destroy_region(c, bounds);
  xcb_clear_area(c, false, w.frame, 0, 0, 0, 0);
  xcb_render_composite(c, XCB_RENDER_PICT_OP_SRC, w.source, XCB_NONE, w.dest, -w.border,
      -w.border, 0, 0, 0, 0, rect.width, rect.height);
}

bool MenuWorker::create_frame(Window &w)
{
  xcb_connection_t *c = connection;
  const auto *formats = xcb_render_util_query_formats(c);
  auto *source = formats ? xcb_render_util_find_visual_format(formats, w.visual) : NULL;
  auto *argb = formats ? xcb_render_util_find_standard_format(formats, XCB_PICT_STANDARD_ARGB_32) : NULL;
  if (!source || !argb) return false;
  xcb_visualid_t visual = 0;
  const auto *screen = xcb_render_query_pict_formats_screens_iterator(formats).data;
  for (auto d = xcb_render_pictscreen_depths_iterator(screen); d.rem && !visual; xcb_render_pictdepth_next(&d))
    for (auto v = xcb_render_pictdepth_visuals_iterator(d.data); v.rem; xcb_render_pictvisual_next(&v))
      if (v.data->format == argb->id)
      {
        visual = v.data->visual;
        break;
      }
  if (!visual) return false;
  w.frame = xcb_generate_id(c);
  w.source = xcb_generate_id(c);
  w.dest = xcb_generate_id(c);
  w.damage = xcb_generate_id(c);
  const auto colormap = xcb_generate_id(c);
  const xcb_window_t root = swell_xcb_screen(c)->root;
  xcb_create_colormap(c, XCB_COLORMAP_ALLOC_NONE, colormap, root, visual);
  const uint32_t values[] = {0, 0, 1, colormap};
  xcb_create_window(c, 32, w.frame, root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
      visual, XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_COLORMAP, values);
  xcb_free_colormap(c, colormap);
  const uint32_t subwindows = XCB_SUBWINDOW_MODE_INCLUDE_INFERIORS;
  xcb_render_create_picture(c, w.source, w.x11_win, source->format, XCB_RENDER_CP_SUBWINDOW_MODE, &subwindows);
  xcb_render_create_picture(c, w.dest, w.frame, argb->id, 0, NULL);
  xcb_damage_create(c, w.damage, w.x11_win, XCB_DAMAGE_REPORT_LEVEL_BOUNDING_BOX);
  return true;
}

bool MenuWorker::configure_frame(Window &w, bool resized, bool shaped)
{
  const MenuEditor &editor = *editors.GetPtr(w.plugin);
  const int scale = editor.parent.scale;
  const int step = scale / std::gcd(scale, SWELL_WAYLAND_SCALE_ONE);
  const int width = w.outer_width(), height = w.outer_height();
  const cairo_rectangle_int_t &r = editor.monitor;
  if (resized && w.shell != &menu && !w.fullscreen && width <= r.width && height <= r.height &&
      (w.x < r.x || w.y < r.y || w.x + width > r.x + r.width || w.y + height > r.y + r.height))
  {
    w.x = r.x + (r.width - width) / 2;
    w.y = r.y + (r.height - height) / 2;
    const uint32_t pos[] = {(uint32_t)w.x, (uint32_t)w.y};
    xcb_configure_window(connection, w.x11_win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, pos);
  }
  const bool first = !w.frame;
  if (first)
  {
    if (!shaped && !w.border && swell_wayland_xwayland_buffer_scale() == 1)
    {
      if (!(width % step) && !(height % step)) return true;
      if (kwin && scale > SWELL_WAYLAND_SCALE_ONE &&
          swell_wayland_pixels(min_logical_size(width, scale), scale) == width &&
          swell_wayland_pixels(min_logical_size(height, scale), scale) == height)
        return true;
    }
    if (!create_frame(w)) return false;
    swell_xwl_detach(w.child);
  }
  const uint32_t bounds[] = {(uint32_t)w.x, (uint32_t)w.y, (uint32_t)((width + step - 1) / step * step),
      (uint32_t)((height + step - 1) / step * step), w.x11_win, XCB_STACK_MODE_BELOW};
  xcb_configure_window(connection, w.frame, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
      XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_SIBLING |
      XCB_CONFIG_WINDOW_STACK_MODE, bounds);
  if (first) xcb_map_window(connection, w.frame);
  if (first || resized) copy_shape(w);
  return true;
}

void MenuWorker::Window::update_input()
{
  input = {};
  if (tooltip) return;
  auto *region = xcb_shape_get_rectangles_reply(worker.connection,
      xcb_shape_get_rectangles(worker.connection, frame ? frame : x11_win, XCB_SHAPE_SK_INPUT), NULL);
  if (!region) return;
  const xcb_rectangle_t *rects = xcb_shape_get_rectangles_rectangles(region);
  const int count = xcb_shape_get_rectangles_rectangles_length(region);
  const RECT bounds = {0, 0, outer_width(), outer_height()};
  for (int i = 0; i < count; ++i)
  {
    const auto &r = rects[i];
    RECT clipped, rect = {r.x, r.y, r.x + r.width, r.y + r.height};
    if (IntersectRect(&clipped, &bounds, &rect)) UnionRect(&input, &input, &clipped);
  }
  free(region);
}

void MenuWorker::Window::attach()
{
  if (child || (shell->frame && !shell->configured)) return;
  const uint32_t id = worker.surface_ids.Get(frame ? frame : x11_win);
  if (!id) return;
  child = swell_xwl_attach(id, shell->anchor.surface, position.x, position.y, shell->anchor.scale, 0,
      shell == &worker.menu ? worker.menu_parent.surface : NULL, tooltip);
  if (child)
  {
    if (shell->frame)
    {
      shell->commit_buffer();
      if (worker.popup && !g_atomic_int_get(&menu_owner)) worker.layout();
    }
    swell_xcb_raise(worker.connection, x11_win);
  }
}

MenuWorker::Window::~Window()
{
  swell_xwl_detach(child);
  if (shell != &worker.menu)
  {
    shell->destroy();
    delete shell;
  }
  if (!frame) return;
  xcb_connection_t *c = worker.connection;
  xcb_damage_destroy(c, damage);
  xcb_render_free_picture(c, dest);
  xcb_render_free_picture(c, source);
  xcb_destroy_window(c, frame);
}

const MenuEditor *MenuWorker::find_editor(xcb_window_t window, xcb_window_t owner, xcb_window_t host,
    uint32_t helper_pid, Window *&dialog)
{
  wl_surface *pressed = owner ? NULL : swell_xwl_last_press(seat_name);
  if (Window *w = find(owner, pressed))
  {
    const MenuEditor *e = editors.GetPtr(w->plugin);
    if (host == w->plugin || same_x_client(connection, window, w->x11_win) ||
        same_x_client(connection, window, e->gui))
    {
      dialog = w->shell == &menu ? menu_dialog : w;
      return e;
    }
  }

  const MenuEditor *only = NULL, *active = NULL;
  const xcb_window_t focus = host ? host : g_wm->active_window();
  int matches = 0;
  for (const auto &kv : editors)
  {
    const MenuEditor &e = kv.val;
    if (!same_x_client(connection, window, e.gui) &&
        !(helper_pid && matches_pid(helper_pid, client_pid(connection, e.gui), true))) continue;
    if (owner)
    {
      if (e.frame == owner || e.container == owner || e.plugin == owner || e.gui == owner) return &e;
      continue;
    }
    if (pressed && e.parent.editor == pressed) return &e;
    if (focus == e.plugin || focus == e.gui) active = &e;
    only = &e;
    ++matches;
  }
  if (!matches && !owner)
    for (Window *w : toplevels)
      if (same_x_client(connection, window, w->x11_win))
      {
        dialog = w;
        return editors.GetPtr(w->plugin);
      }
  const MenuEditor *editor = matches == 1 ? only : active;
  dialog = NULL;
  if (editor)
    for (int i = toplevels.GetSize() - 1; i >= 0; --i)
      if (toplevels.Get(i)->plugin == editor->plugin)
      {
        dialog = toplevels.Get(i);
        break;
      }
  return editor;
}

bool MenuWorker::add(xcb_window_t w, xcb_window_t host, Action action)
{
  if (find(w)) return true;
  xcb_connection_t *conn = connection;
  if (same_x_client(conn, w, g_wm->host_focus_window()) ||
      same_x_client(conn, w, xcb_get_setup(conn)->resource_id_base)) return false;
  bool local = false;
  for (const auto &kv : editors)
    if (same_x_client(conn, w, kv.val.gui))
    {
      local = true;
      break;
    }
  const auto transient = xcb_icccm_get_wm_transient_for(conn, w);
  const xcb_atom_t type = g_wm->window_type_atom(conn, w);
  xcb_window_t owner = XCB_NONE;
  xcb_icccm_get_wm_transient_for_reply(conn, transient, &owner, NULL);
  const WMAtoms &atoms = g_wm->atoms();
  if (!host && !local && type != atoms._NET_WM_WINDOW_TYPE_DIALOG && !toplevels.GetSize()) return false;
  const auto attributes = xcb_get_window_attributes(conn, w);
  if (owner && (owner == swell_xcb_screen(conn)->root || !window_is_visible(conn, owner))) owner = XCB_NONE;
  auto *attr = xcb_get_window_attributes_reply(conn, attributes, NULL);
  const bool mapped = attr && attr->_class == XCB_WINDOW_CLASS_INPUT_OUTPUT &&
      attr->map_state == XCB_MAP_STATE_VIEWABLE;
  const bool override_redirect = attr && attr->override_redirect;
  const xcb_visualid_t visual = attr ? attr->visual : 0;
  const uint32_t events = attr ? attr->all_event_masks : 0;
  free(attr);
  if (!mapped) return false;
  Window *owner_dialog = NULL;
  const uint32_t helper_pid = !local && !override_redirect && type == atoms._NET_WM_WINDOW_TYPE_DIALOG ?
      client_pid(conn, w) : 0;
  const MenuEditor *e = w == host ? editors.GetPtr(host) : find_editor(w, owner, host, helper_pid, owner_dialog);
  if (!e && host) e = editors.GetPtr(host);
  if (!e) return false;
  const MenuEditor &editor = *e;
  if (!host)
  {
    if (override_redirect)
    {
      if ((owner && type == atoms._NET_WM_WINDOW_TYPE_DIALOG) || type == atoms._NET_WM_WINDOW_TYPE_COMBO)
        action = g_wm->xembed_mapped(conn, w) == 1 ? XEMBED : POPUP;
      else if (!atoms.is_menu(type) && !(owner_dialog && type == atoms._NET_WM_WINDOW_TYPE_TOOLTIP))
        return false;
    }
    else
    {
      if ((type != atoms._NET_WM_WINDOW_TYPE_NORMAL && type != atoms._NET_WM_WINDOW_TYPE_DIALOG) ||
          w == editor.gui || w == editor.plugin || (!owner && !editor.parent.role)) return false;
      WMWindowState state;
      g_wm->read_map_state(conn, w, state);
      if (!state.can_close) return false;
      action = g_wm->is_toplevel(conn, w, type, &state) ? DIALOG : POPUP;
    }
  }
  xcb_shape_select_input(conn, w, true);
  const auto shape = xcb_shape_query_extents(conn, w);
  auto *r = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, w), NULL);
  auto *extents = xcb_shape_query_extents_reply(conn, shape, NULL);
  const bool shaped = extents && extents->bounding_shaped;
  const bool empty = shaped && (!extents->bounding_shape_extents_width || !extents->bounding_shape_extents_height);
  free(extents);
  if (!r) return false;
  Window *p = new Window(*this, w, editor.plugin, visual, *r);
  free(r);
  p->xembed = action == XEMBED;
  p->fullscreen = p->xembed && covers_monitor(conn, p->x, p->y, p->width, p->height);
  const cairo_rectangle_int_t &monitor = editor.monitor;
  if (p->fullscreen && !p->x && !p->y && (monitor.x || monitor.y))
  {
    p->x = monitor.x;
    p->y = monitor.y;
    p->width = monitor.width;
    p->height = monitor.height;
    swell_xcb_move_resize(conn, w, p->x, p->y, p->width, p->height);
  }
  const bool dialog = action == DIALOG || p->fullscreen;
  const PopupParent &parent =
      owner_dialog && (owner || action == DIALOG) ? owner_dialog->shell->anchor : editor.parent;
  const bool other = !dialog && popups.GetSize() && popups.Get(0)->plugin != editor.plugin;
  if (other && !popup) clear_popups();
  if ((dialog ? !p->create_toplevel(parent) : other && popup) ||
      !configure_frame(*p, true, shaped) || !(dialog ? toplevels : popups).Add(p))
  {
    delete p;
    return false;
  }
  if (dialog)
  {
    if (!g_atomic_int_add(editor.dialogs, 1) && editor.parent.role)
    {
      g_atomic_int_inc(&dialog_count);
      if (editor.parent.owner) xdg_toplevel_set_parent(editor.parent.toplevel, editor.parent.owner);
      swell_wayland_block_host_input(display, editor.parent.surface, true);
    }
    p->attach();
    const uint32_t property = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(conn, w, XCB_CW_EVENT_MASK, &property);
    xcb_set_input_focus(conn, XCB_INPUT_FOCUS_PARENT, w, XCB_CURRENT_TIME);
    return true;
  }
  p->empty_shape = empty;
  p->tooltip = type == atoms._NET_WM_WINDOW_TYPE_TOOLTIP ||
      (p->xembed && (events & XCB_EVENT_MASK_POINTER_MOTION) &&
          !(events & (XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE)));
  p->update_input();
  if (!popup) menu_dialog = owner_dialog;
  layout();
  return popups.GetSize() != 0;
}

void MenuWorker::clear_popups()
{
  popups.Empty(true);
  hide_menu();
  menu_dialog = NULL;
  g_atomic_int_set(&menu_owner, 0);
}

void MenuWorker::remove(Window *w)
{
  if (w->shell != &menu)
  {
    if (w == menu_dialog) clear_popups();
    const auto &editor = *editors.GetPtr(w->plugin);
    toplevels.DeletePtr(w, true);
    if (g_atomic_int_dec_and_test(editor.dialogs) && editor.parent.role)
    {
      g_atomic_int_dec_and_test(&dialog_count);
      swell_wayland_block_host_input(display, editor.parent.surface, false);
    }
  }
  else
  {
    popups.DeletePtr(w, true);
    if (popups.GetSize()) layout();
    else clear_popups();
  }
}

void MenuWorker::Window::update_size()
{
  if (fullscreen && shell->viewport && shell->width && shell->height)
  {
    shell->anchor.scale = wdl_max(swell_wayland_output_scale(outer_width(), shell->width, 1),
        swell_wayland_output_scale(outer_height(), shell->height, 1));
    swell_xwl_set_scale(child, shell->anchor.scale);
    return;
  }
  const int scale = shell->anchor.scale;
  if (swell_wayland_pixels(shell->width, scale) != outer_width())
    shell->width = wdl_max(1, min_logical_size(outer_width(), scale));
  if (swell_wayland_pixels(shell->height, scale) != outer_height())
    shell->height = wdl_max(1, min_logical_size(outer_height(), scale));
}

bool MenuWorker::Window::create_toplevel(const PopupParent &parent)
{
  shell = new ShellSurface;
  PopupParent &anchor = shell->anchor;
  anchor.app_id = parent.app_id;
  anchor.scale = parent.scale;
  if (!worker.init_decor() || !(shell->content = wl_compositor_create_surface(worker.decor_compositor))) return false;
  static libdecor_frame_interface callbacks = {frame_configure, frame_close, frame_commit, frame_dismiss};
  shell->frame = libdecor_decorate(worker.decor, shell->content, &callbacks, this);
  if (!shell->frame || wl_display_roundtrip(worker.decor_display) < 0) return false;
  anchor.surface = (wl_surface *)swell_xwl_dialog_proxy((wl_proxy *)shell->content);
  anchor.role = (xdg_surface *)swell_xwl_dialog_proxy((wl_proxy *)libdecor_frame_get_xdg_surface(shell->frame));
  anchor.toplevel = (xdg_toplevel *)swell_xwl_dialog_proxy((wl_proxy *)libdecor_frame_get_xdg_toplevel(shell->frame));
  if (!anchor.surface || !anchor.role || !anchor.toplevel) return false;
  anchor.editor = anchor.surface;
  shell->shm = worker.decor_shm;
  wl_surface_set_input_region(anchor.surface, worker.empty_input);
  if (worker.viewporter) shell->viewport = wp_viewporter_get_viewport(worker.viewporter, anchor.surface);
  if (anchor.app_id) libdecor_frame_set_app_id(shell->frame, anchor.app_id);
  xdg_toplevel_set_parent(anchor.toplevel, parent.toplevel);
  if (fullscreen) swell_xwl_set_fullscreen(anchor, bounds());
  else if (worker.dialogs && parent.toplevel)
  {
    shell->dialog = xdg_wm_dialog_v1_get_xdg_dialog(worker.dialogs, anchor.toplevel);
    if (shell->dialog) xdg_dialog_v1_set_modal(shell->dialog);
  }
  update_size();
  update_properties();
  libdecor_frame_map(shell->frame);
  return true;
}

void MenuWorker::Window::update_decorations()
{
  const bool decorated = !fullscreen && g_wm->window_decorated(worker.connection, x11_win);
  if (libdecor_frame_is_visible(shell->frame) != decorated)
    libdecor_frame_set_visibility(shell->frame, decorated);
}

void MenuWorker::Window::update_properties()
{
  const int scale = shell->anchor.scale;
  const RECT limits = fullscreen ? RECT{} : window_size_limits(worker.connection, x11_win);
  const int min_w = min_logical_size(limits.left + 2 * border, scale);
  const int min_h = min_logical_size(limits.top + 2 * border, scale);
  const int max_w = limits.right ? min_logical_size(limits.right + 2 * border, scale) : 0;
  const int max_h = limits.bottom ? min_logical_size(limits.bottom + 2 * border, scale) : 0;
  WDL_FastString title;
  read_modal_title(worker.connection, x11_win, title);
  fixed_size = min_w && min_h && min_w == max_w && min_h == max_h;
  if (fixed_size)
    libdecor_frame_unset_capabilities(shell->frame, LIBDECOR_ACTION_RESIZE);
  else
    libdecor_frame_set_capabilities(shell->frame, LIBDECOR_ACTION_RESIZE);
  libdecor_frame_set_min_content_size(shell->frame, min_w, min_h);
  libdecor_frame_set_max_content_size(shell->frame, max_w, max_h);
  libdecor_frame_set_title(shell->frame, title.Get());
  shell->commit();
}

void MenuWorker::Window::frame_close(libdecor_frame *, void *data)
{
  auto *w = (Window *)data;
  modal_request_close(w->worker.connection, w->x11_win);
}

void MenuWorker::Window::frame_configure(libdecor_frame *frame, libdecor_configuration *configuration, void *data)
{
  auto *w = (Window *)data;
  ShellSurface &s = *w->shell;
  libdecor_window_state state;
  if (libdecor_configuration_get_window_state(configuration, &state))
  {
    const bool active = state & LIBDECOR_WINDOW_STATE_ACTIVE;
    if (active && !s.active && w->child && !g_atomic_int_get(&menu_owner))
      swell_xcb_raise(w->worker.connection, w->x11_win);
    s.active = active;
  }
  int width, height;
  if (!w->fixed_size && libdecor_configuration_get_content_size(configuration, frame, &width, &height) &&
      width > 0 && height > 0 && (width != s.width || height != s.height))
  {
    const int cx = swell_wayland_pixels(width, s.anchor.scale), cy = swell_wayland_pixels(height, s.anchor.scale);
    if (cx > 0 && cy > 0 && cx <= max_window_size_pixels && cy <= max_window_size_pixels)
    {
      s.width = width;
      s.height = height;
      const int xw = wdl_max(1, cx - 2 * w->border), xh = wdl_max(1, cy - 2 * w->border);
      if (w->fullscreen)
        w->update_size();
      else if (xw != w->width || xh != w->height)
        resize_x_window(w->worker.connection, w->x11_win, xw, xh);
    }
  }
  const bool first = !s.configured;
  if (first) w->update_decorations();
  s.configured = true;
  s.commit(configuration);
  if (first && wl_display_roundtrip(w->worker.decor_display) >= 0) w->attach();
}

void MenuWorker::Window::frame_commit(libdecor_frame *, void *data)
{
  wl_surface_commit(((Window *)data)->shell->content);
}

POINT MenuWorker::popup_offset(const RECT &canvas, int index, bool shadow) const
{
  const Window *p = popups.Get(index);
  const RECT r = p->bounds();
  const int w = r.right - r.left, h = r.bottom - r.top;
  const Window *parent = NULL;
  int distance = INT_MAX;
  for (int i = shadow ? popups.GetSize() : index; i > 0;)
  {
    const Window *m = popups.Get(--i);
    if (!m->is_menu()) continue;
    const RECT b = m->bounds();
    const int dx = wdl_max(r.left, b.left) - wdl_min(r.right, b.right);
    const int dy = wdl_max(r.top, b.top) - wdl_min(r.bottom, b.bottom);
    const int d = dx == 0 ? dy : dy == 0 ? dx : wdl_max(dx, 0) + wdl_max(dy, 0);
    if (d < distance)
    {
      parent = m;
      distance = d;
    }
  }
  if (shadow) return parent ? parent->offset : POINT{};
  const POINT offset = parent ? parent->offset : p->offset;
  int left = r.left + offset.x, top = r.top + offset.y;
  if (parent)
  {
    RECT b = parent->bounds();
    OffsetRect(&b, offset.x, offset.y);
    if (left + w > canvas.right && left >= (b.left + b.right) / 2 && b.left - w >= canvas.left)
      left = b.left - w;
    else if (left < canvas.left && left + w <= (b.left + b.right) / 2 && b.right + w <= canvas.right)
      left = b.right;

    RECT target = parent->input;
    OffsetRect(&target, b.left, b.top);
    const int dx = wdl_clamp(left, target.left - p->input.right, target.right - p->input.left) - left;
    const int dy = wdl_clamp(top, target.top - p->input.bottom, target.bottom - p->input.top) - top;
    if (!dy && abs(dx) < abs(offset.y)) left += dx;
    if (!dx && abs(dy) < abs(offset.x)) top += dy;
  }
  return {wdl_max(canvas.left, wdl_min(left, canvas.right - w)) - r.left,
      wdl_max(canvas.top, wdl_min(top, canvas.bottom - h)) - r.top};
}

void MenuWorker::place_menu()
{
  const int scale = menu_parent.scale;
  const int left = origin.x + swell_wayland_pixels(menu_pos.x - menu_parent.x, scale);
  const int top = origin.y + swell_wayland_pixels(menu_pos.y - menu_parent.y, scale);
  const RECT canvas = {left, top, left + swell_wayland_pixels(menu.width, scale),
      top + swell_wayland_pixels(menu.height, scale)};
  for (int shadows = 0; shadows <= 1; ++shadows)
    for (int i = 0; i < popups.GetSize(); ++i)
    {
      auto *p = popups.Get(i);
      if (p->visible && (!p->is_menu()) == shadows) p->offset = popup_offset(canvas, i, shadows);
    }
  for (Window *p : popups)
  {
    if (!p->visible) continue;
    const POINT pos = {floor_scale(p->x + p->offset.x - left, scale),
        floor_scale(p->y + p->offset.y - top, scale)};
    if (p->child && (p->position.x != pos.x || p->position.y != pos.y))
      swell_xwl_move(p->child, pos.x, pos.y);
    p->position = pos;
    p->attach();
  }
}

void MenuWorker::attach_windows()
{
  for (Window *w : toplevels) w->attach();
  if (menu.configured)
    for (Window *w : popups)
      if (w->visible && !w->child)
      {
        w->attach();
        if (w->child) wl_surface_commit(menu.anchor.surface);
      }
}

void MenuWorker::layout()
{
  if (!popups.GetSize()) return;
  const MenuEditor &editor = *editors.GetPtr(popups.Get(0)->plugin);
  xcb_screen_t *screen = swell_xcb_screen(connection);
  const auto outputs = xcb_randr_get_monitors(connection, screen->root, true);
  const bool translated = menu_dialog || swell_xcb_translate(connection, editor.plugin, screen->root,
      editor.clip.left, editor.clip.top, &origin.x, &origin.y);
  auto *monitors = xcb_randr_get_monitors_reply(connection, outputs, NULL);
  RECT bounds = {};
  Window *first = NULL;
  for (Window *p : popups)
  {
    const RECT r = p->empty_shape ? RECT{} : p->bounds();
    RECT monitor = {0, 0, screen->width_in_pixels, screen->height_in_pixels}, overlap;
    p->visible = (!monitors || !monitors->nMonitors) && IntersectRect(&overlap, &monitor, &r);
    if (monitors)
      for (auto it = xcb_randr_get_monitors_monitors_iterator(monitors); it.rem; xcb_randr_monitor_info_next(&it))
      {
        monitor = {it.data->x, it.data->y, it.data->x + it.data->width, it.data->y + it.data->height};
        if ((p->visible = !!IntersectRect(&overlap, &monitor, &r))) break;
      }
    if (!p->visible)
    {
      swell_xwl_detach(p->child);
      continue;
    }
    UnionRect(&bounds, &bounds, &r);
    if (!first && p->is_menu()) first = p;
  }
  free(monitors);
  if (!translated) return;
  if (first)
  {
    const RECT r = first->bounds();
    const int dx = wdl_max(r.left - bounds.left, bounds.right - r.right);
    bounds.left = r.left - dx;
    bounds.right = r.right + dx;
  }
  else if (!menu_dialog)
    for (Window *w : toplevels)
      if (w->child && w->plugin == editor.plugin && bounds.left < w->x && bounds.top < w->y &&
          bounds.right > w->x + w->outer_width() && bounds.bottom > w->y + w->outer_height())
      {
        menu_dialog = w;
        break;
      }
  if (menu_dialog)
  {
    origin = {menu_dialog->x + menu_dialog->border, menu_dialog->y + menu_dialog->border};
    menu_dialog->shell->anchor.seat = seat_name;
  }
  OffsetRect(&bounds, -origin.x, -origin.y);
  if (popup && !!first != !!g_atomic_int_get(&menu_owner)) hide_menu();
  g_atomic_int_set(&menu_owner, first ? (gint)editor.plugin : 0);
  if (bounds.right <= bounds.left || bounds.bottom <= bounds.top)
  {
    if (popup) hide_menu();
    return;
  }
  const PopupParent &parent = menu_dialog ? menu_dialog->shell->anchor : editor.parent;
  const int width = menu_dialog ? menu_dialog->width : editor.clip.right - editor.clip.left;
  const int height = menu_dialog ? menu_dialog->height : editor.clip.bottom - editor.clip.top;
  const int inset = (parent.scale + SWELL_WAYLAND_SCALE_ONE - 1) / SWELL_WAYLAND_SCALE_ONE;
  if (first && first->child) UnionRect(&bounds, &bounds, &menu_bounds);
  bounds.left = wdl_min(bounds.left, width - inset);
  bounds.top = wdl_min(bounds.top, height - inset);
  bounds.right = wdl_max(bounds.right, inset);
  bounds.bottom = wdl_max(bounds.bottom, inset);
  if (!show_menu(parent, bounds))
  {
    clear_popups();
    return;
  }
  if (menu.configured) place_menu();
  wl_surface_commit(menu.anchor.surface);
}

void MenuWorker::event(xcb_generic_event_t *e)
{
  const int type = e->response_type & 0x7f;
  bool modal = false;
  if (type == XCB_CONFIGURE_REQUEST)
  {
    const auto *r = (xcb_configure_request_event_t *)e;
    Window *w = find_xwindow(toplevels, r->window);
    modal = w && !w->fullscreen;
    if (modal && seat && (r->value_mask & (XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y)) &&
        (w->x != r->x || w->y != r->y) && w->width == r->width && w->height == r->height)
    {
      const auto &anchor = w->shell->anchor;
      if (uint32_t serial = swell_xwl_move_serial(seat_name, anchor.surface))
        xdg_toplevel_move(anchor.toplevel, seat, serial);
    }
  }
  if (g_wm->handle_root_event(connection, e, modal)) return;
  if (g_randr_event >= 0 && type == g_randr_event + XCB_RANDR_NOTIFY)
  {
    const auto *event = (xcb_randr_notify_event_t *)e;
    const auto &r = event->u.cc;
    if (event->subCode == XCB_RANDR_NOTIFY_CRTC_CHANGE && r.width && r.height)
      for (Window *w : toplevels)
        if (w->fullscreen && w->x == r.x && w->y == r.y &&
            (w->resize_sequence || w->width != r.width || w->height != r.height))
          w->resize_sequence = resize_x_window(connection, w->x11_win, r.width, r.height);
  }
  else if (type == g_damage_event_base + XCB_DAMAGE_NOTIFY)
  {
    const auto *damage = (xcb_damage_notify_event_t *)e;
    Window *f = find(damage->drawable);
    if (f && f->frame && f->damage == damage->damage)
    {
      xcb_damage_subtract(connection, f->damage, XCB_NONE, XCB_NONE);
      const auto &r = damage->area;
      xcb_render_composite(connection, XCB_RENDER_PICT_OP_SRC, f->source, XCB_NONE, f->dest,
          r.x, r.y, 0, 0, r.x + f->border, r.y + f->border, r.width, r.height);
    }
  }
  else if (type == XCB_MAP_NOTIFY)
  {
    const auto *map = (xcb_map_notify_event_t *)e;
    add(map->window);
  }
  else if (type == XCB_UNMAP_NOTIFY || type == XCB_DESTROY_NOTIFY)
  {
    const auto w = type == XCB_UNMAP_NOTIFY ? ((xcb_unmap_notify_event_t *)e)->window :
        ((xcb_destroy_notify_event_t *)e)->window;
    surface_ids.Delete(w);
    if (Window *p = find(w)) remove(p);
  }
  else if (type == XCB_CONFIGURE_NOTIFY)
  {
    const auto *r = (xcb_configure_notify_event_t *)e;
    Window *w = find(r->window);
    if (!w) return;
    if (w->resize_sequence && (int32_t)(e->full_sequence - w->resize_sequence) < 0) return;
    const bool our_resize = w->resize_sequence && e->full_sequence == w->resize_sequence;
    w->resize_sequence = 0;
    const bool moved = w->x != r->x || w->y != r->y;
    const bool border_changed = w->border != r->border_width;
    const bool resized = w->set_geometry(*r);
    if (w->xembed && !our_resize && (resized || moved) &&
        w->fullscreen != covers_monitor(connection, w->x, w->y, w->width, w->height))
    {
      const auto plugin = w->plugin;
      remove(w);
      add(r->window, plugin, XEMBED);
      return;
    }
    configure_frame(*w, resized);
    if (w->shell == &menu)
    {
      if (resized) w->update_input();
      layout();
    }
    else if (resized)
    {
      w->update_size();
      if (border_changed) w->update_properties();
      else w->shell->commit();
    }
  }
  else if (type == XCB_CLIENT_MESSAGE)
  {
    auto *msg = (xcb_client_message_event_t *)e;
    if (msg->type == g_wm->atoms().surface_id)
    {
      const uint32_t id = msg->data.data32[0];
      surface_ids.Insert(msg->window, id);
      xcb_send_event(connection, false, g_wm->host_focus_window(), XCB_EVENT_MASK_NO_EVENT,
          (const char *)msg);
      attach_windows();
    }
  }
  else if (type == XCB_PROPERTY_NOTIFY)
  {
    auto *property = (xcb_property_notify_event_t *)e;
    if (Window *w = find_xwindow(toplevels, property->window))
    {
      if (property->atom == g_wm->atoms().motif_hints && w->shell->configured)
        w->update_decorations();
      else if (w->shell->configured && (property->atom == g_wm->atoms()._NET_WM_NAME ||
          property->atom == XCB_ATOM_WM_NAME || property->atom == XCB_ATOM_WM_NORMAL_HINTS))
        w->update_properties();
    }
  }
  else if (type == shape_event)
  {
    const auto *ev = (xcb_shape_notify_event_t *)e;
    Window *window = find(ev->affected_window);
    if (!window) return;
    if (window->frame) copy_shape(*window, ev->shape_kind != XCB_SHAPE_SK_INPUT);
    else if (ev->shape_kind == XCB_SHAPE_SK_BOUNDING && ev->shaped)
      configure_frame(*window, false, true);
    if (window->shell == &menu)
    {
      if (ev->shape_kind == XCB_SHAPE_SK_BOUNDING)
        window->empty_shape = ev->shaped && (!ev->extents_width || !ev->extents_height);
      window->update_input();
      layout();
    }
  }
}

static xcb_keycode_t escape_keycode(xcb_connection_t *connection)
{
  xcb_key_symbols_t *symbols = xcb_key_symbols_alloc(connection);
  xcb_keycode_t *codes = symbols ? xcb_key_symbols_get_keycode(symbols, XKB_KEY_Escape) : NULL;
  const xcb_keycode_t key = codes ? *codes : 0;
  free(codes);
  if (symbols) xcb_key_symbols_free(symbols);
  return key;
}

void MenuWorker::dismiss()
{
  if (!g_atomic_int_get(&menu_owner)) return;
  const xcb_window_t focus = input_focus(connection);
  xcb_window_t window = focus, restore = XCB_NONE;
  bool dialog = false;
  for (int depth = 0; window > XCB_INPUT_FOCUS_POINTER_ROOT && depth < 64; ++depth)
  {
    if (menu_dialog && window == menu_dialog->x11_win)
    {
      dialog = true;
      break;
    }
    if (window == popups.Get(0)->plugin || find_xwindow(popups, window))
    {
      restore = menu_dialog ? menu_dialog->x11_win : g_wm->host_focus_window();
      break;
    }
    window = window_parent(connection, window);
  }
  const xcb_keycode_t key = escape_keycode(connection);
  for (int i = dialog ? 0 : popups.GetSize() - 1; key && i >= 0; --i)
  {
    const xcb_window_t target = dialog ? focus : popups.Get(i)->x11_win;
    forward_key(connection, target, key, 0, true);
    forward_key(connection, target, key, 0, false);
  }
  if (restore) xcb_set_input_focus(connection, XCB_INPUT_FOCUS_PARENT, restore, XCB_CURRENT_TIME);
}

void MenuWorker::close_windows(xcb_window_t plugin, bool remove_views)
{
  if (popups.GetSize() && (!plugin || popups.Get(0)->plugin == plugin))
  {
    if (plugin) dismiss();
    if (remove_views) clear_popups();
  }
  for (int i = toplevels.GetSize() - 1; i >= 0; --i)
  {
    Window *w = toplevels.Get(i);
    if (plugin && w->plugin != plugin) continue;
    if (plugin && w->x11_win != plugin) modal_request_close(connection, w->x11_win);
    if (remove_views) remove(w);
  }
}

int MenuWorker::dispatch()
{
  Command cmd;
  ssize_t n;
  do n = recv(sockets[1], &cmd, sizeof(cmd), MSG_DONTWAIT); while (n < 0 && errno == EINTR);
  bool processed = n == sizeof(cmd);
  if (processed)
  {
    bool claimed = true;
    switch (cmd.action)
    {
      case UPDATE:
      {
        const MenuEditor *old = editors.GetPtr(cmd.window);
        if (old && (old->gui != cmd.editor.gui || old->parent.role != cmd.editor.parent.role))
          close_windows(cmd.window, true);
        if (cmd.editor.gui) editors.Insert(cmd.window, cmd.editor);
        else editors.Delete(cmd.window);
        if (popups.GetSize() && popups.Get(0)->plugin == cmd.window) layout();
        break;
      }
      case DIALOG:
      case POPUP:
      case XEMBED:
        claimed = add(cmd.window, cmd.editor.plugin, cmd.action);
        break;
      case CLOSE: close_windows(cmd.window); break;
      case DISMISS: dismiss(); break;
    }
    do n = send(sockets[1], &claimed, sizeof(claimed), MSG_NOSIGNAL); while (n < 0 && errno == EINTR);
    if (n != sizeof(claimed)) return -1;
  }
  else if (n == sizeof(XWaylandCursor))
  {
    XWaylandCursor cursor;
    memcpy(&cursor, &cmd, sizeof(cursor));
    WDL_FastString name;
    if (cursor.surface) free(read_cursor(connection, name));
    swell_xwl_set_cursor(cursor, name.Get());
    processed = true;
  }
  else if (n == sizeof(uint32_t))
  {
    attach_windows();
    processed = true;
  }
  else if (n >= 0 || errno != EAGAIN) return -1;
  for (int i = 0; i < 64; ++i)
  {
    xcb_generic_event_t *e = xcb_poll_for_event(connection);
    if (!e) break;
    processed = true;
    event(e);
    free(e);
  }
  xcb_flush(connection);
  return xcb_connection_has_error(connection) ? -1 : (int)processed;
}

void MenuWorker::release_root()
{
  if (xcb_connection_has_error(connection)) return;
  const uint32_t none = 0;
  xcb_change_window_attributes(connection, swell_xcb_screen(connection)->root, XCB_CW_EVENT_MASK, &none);
  swell_xcb_sync(connection);
  while (xcb_generic_event_t *e = xcb_poll_for_queued_event(connection))
  {
    g_wm->handle_root_event(connection, e);
    free(e);
  }
  xcb_flush(connection);
}

gpointer MenuWorker::run(gpointer data)
{
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &signals, NULL);

  auto *self = (MenuWorker *)data;
  xcb_connection_t *conn = self->connection;
  const auto *shape = xcb_get_extension_data(conn, &xcb_shape_id);
  xcb_discard_reply(conn, xcb_damage_query_version(conn, 1, 1).sequence);
  xcb_discard_reply(conn, xcb_xfixes_query_version(conn, 2, 0).sequence);
  if (g_randr_event >= 0)
    xcb_randr_select_input(conn, swell_xcb_screen(conn)->root, XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE);
  const auto xkb_req = xcb_xkb_use_extension(conn, 1, 0);
  free(xcb_xkb_use_extension_reply(conn, xkb_req, NULL));
  if (shape && shape->present)
  {
    self->shape_event = shape->first_event + XCB_SHAPE_NOTIFY;
    if (self->init_shell()) self->dispatch_events();
    self->close_windows(XCB_NONE, true);
    self->close_decor();
    self->destroy_shell();
  }
  self->release_root();
  shutdown(self->sockets[1], SHUT_RDWR);
  close(self->sockets[1]);
  return NULL;
}

bool MenuWorker::request(Action action, xcb_window_t window, const MenuEditor &editor)
{
  swell_wayland_cancel_read();
  const Command cmd = {editor, action, window};
  ssize_t n;
  do n = send(sockets[0], &cmd, sizeof(cmd), MSG_NOSIGNAL); while (n < 0 && errno == EINTR);
  if (n != sizeof(cmd)) return false;
  bool claimed;
  do n = recv(sockets[0], &claimed, sizeof(claimed), 0); while (n < 0 && errno == EINTR);
  return n == sizeof(claimed) && claimed;
}

static MenuWorker *s_menu_worker;
static pid_t s_worker_owner;

static void stop_worker()
{
  if (!s_menu_worker || s_worker_owner != getpid()) return;
  g_source_remove(s_menu_worker->watch);
  swell_wayland_cancel_read();
  shutdown(s_menu_worker->sockets[0], SHUT_RDWR);
  g_thread_join(s_menu_worker->thread);
  close(s_menu_worker->sockets[0]);
  delete s_menu_worker;
  s_menu_worker = NULL;
  g_wm->redirect_root(true);
  xcb_flush(wm_connection());
}

static gboolean worker_exited(gint, GIOCondition, gpointer)
{
  stop_worker();
  return G_SOURCE_REMOVE;
}

static void start_worker()
{
  if (s_worker_owner) return;
  wl_display *display = swell_wayland_display();
  if (!display) return;
  auto *worker = new MenuWorker(display);
  xcb_test_fake_input(wm_connection(), XCB_MOTION_NOTIFY, true, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
  g_wm->redirect_root(false);
  swell_xcb_sync(wm_connection());
  const uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT;
  xcb_connection_t *conn = worker->connection;
  const xcb_window_t root = swell_xcb_screen(wm_connection())->root;
  xcb_generic_error_t *error = xcb_request_check(conn,
      xcb_change_window_attributes_checked(conn, root, XCB_CW_EVENT_MASK, &mask));
  if (error || xcb_connection_has_error(conn) ||
      socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, worker->sockets) < 0 ||
      !(worker->thread = g_thread_try_new("xwayland-menu", MenuWorker::run, worker, NULL)))
  {
    worker->release_root();
    free(error);
    if (worker->sockets[0] >= 0) close(worker->sockets[0]);
    if (worker->sockets[1] >= 0) close(worker->sockets[1]);
    delete worker;
    g_wm->redirect_root(true);
    xcb_flush(wm_connection());
    return;
  }
  s_worker_owner = getpid();
  s_menu_worker = worker;
  worker->watch = g_unix_fd_add(worker->sockets[0], (GIOCondition)(G_IO_HUP | G_IO_ERR), worker_exited, NULL);
  atexit(stop_worker);
}

static void update_worker_editor(Capture *c)
{
  PopupParent parent;
  if (!s_menu_worker || !c || !c->gui_win || !c->view) return;
  if (!swell_wayland_popup_parent(c->view, parent) || !parent.role)
  {
    forget_worker_editor(c);
    return;
  }
  const xcb_window_t gui = c->gui_win, plugin = c->plugin_win;
  const XWaylandBridge *bridge = g_bridges.Get(c->hwnd);
  if (!bridge) return;
  MenuEditor &e = c->worker_editor;
  if (e.gui != gui || e.plugin != plugin || memcmp(&e.clip, &bridge->clip, sizeof(e.clip)) ||
      e.parent.role != parent.role || e.parent.seat != parent.seat ||
      e.parent.toplevel != parent.toplevel || e.parent.owner != parent.owner ||
      e.parent.x != parent.x || e.parent.y != parent.y || e.parent.scale != parent.scale ||
      e.parent.surface != parent.surface || e.parent.editor != parent.editor ||
      memcmp(&e.monitor, &bridge->monitor_bounds, sizeof(e.monitor)))
  {
    e.monitor = bridge->monitor_bounds;
    e.parent = parent;
    e.frame = c->frame_win;
    e.container = c->parent_win;
    e.plugin = plugin;
    e.gui = gui;
    e.clip = bridge->clip;
    e.dialogs = &c->worker_dialogs;
    if (!s_menu_worker->request(MenuWorker::UPDATE, plugin, e)) stop_worker();
  }
}

static void forget_worker_editor(Capture *c)
{
  if (!c->worker_editor.plugin) return;
  if (s_menu_worker && !s_menu_worker->request(MenuWorker::UPDATE, c->worker_editor.plugin)) stop_worker();
  c->worker_editor = {};
}

static bool handle_new_window(xcb_window_t win, Capture *c, bool override_redirect)
{
  if (!s_menu_worker || !c->worker_editor.gui) return false;
  const auto type = g_wm->window_type(win, override_redirect);
  if (type == XWaylandWM::DRAG_ICON) return false;
  const auto action = type == XWaylandWM::NORMAL ? MenuWorker::DIALOG :
      type == XWaylandWM::XEMBED_POPUP ? MenuWorker::XEMBED : MenuWorker::POPUP;
  return s_menu_worker->request(action, win, c->worker_editor);
}

static bool fits_monitor(const cairo_rectangle_int_t &monitor, int width, int height)
{
  return width <= monitor.width && height <= monitor.height;
}

static void place_container(XWaylandBridge *bridge, int width, int height, const RECT &clip)
{
  xcb_connection_t *connection = wm_connection();
  POINT &origin = bridge->origin;
  if (!bridge->cap || !worker_has_window(bridge->cap))
  {
    if (!bridge->monitor_bounds.width) bridge->monitor_bounds = capture_monitor(bridge);
    const auto &bounds = bridge->monitor_bounds;
    const int dx = wdl_max(bounds.width - width, 0), dy = wdl_max(bounds.height - height, 0);
    if (bridge->cap && bridge->cap->view_buttons)
    {
      origin.x = wdl_clamp(origin.x, bounds.x, bounds.x + dx);
      origin.y = wdl_clamp(origin.y, bounds.y, bounds.y + dy);
    }
    else origin = {bounds.x + dx / 2, bounds.y + dy / 2};
  }
  swell_xcb_move_resize(connection, bridge->parent, -clip.left, -clip.top, width, height);
  const int step = swell_wayland_xwayland_buffer_scale();
  const int w = wdl_max(1, clip.right - clip.left), h = wdl_max(1, clip.bottom - clip.top);
  swell_xcb_move_resize(connection, bridge->frame, origin.x + clip.left, origin.y + clip.top,
      ((w + step - 1) / step) * step, ((h + step - 1) / step) * step);
  xcb_flush(connection);
}

void xw_bridge_update_monitor(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge || !bridge->view || !bridge->width) return;
  Capture *c = bridge->cap;
  if (c)
  {
    c->monitor_pending = worker_has_window(c) || c->view_buttons;
    if (c->monitor_pending) return;
  }
  const auto bounds = capture_monitor(bridge);
  if (!memcmp(&bounds, &bridge->monitor_bounds, sizeof(bounds))) return;
  if (fits_monitor(bridge->monitor_bounds, bridge->width, bridge->height) !=
      fits_monitor(bounds, bridge->width, bridge->height))
    PostMessage(hwnd, WM_SIZE, SIZE_RESTORED, 0);
  bridge->monitor_bounds = bounds;
  place_container(bridge, bridge->width, bridge->height, bridge->clip);
  if (c) update_worker_editor(c);
}

static void attach_direct_editor(XWaylandBridge *b)
{
  if (b->direct || !b->surface_id) return;
  int scale;
  wl_surface *parent = swell_wayland_view_surface(b->view, &scale);
  if (parent) b->direct = swell_xwl_attach(b->surface_id, parent, 0, 0, scale, b->frame);
}

static bool try_create_plugin(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge || bridge->external_gl) return true;
  attach_direct_editor(bridge);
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
      Capture *c = setup_capture(bridge, plugin, hwnd);
      if (!c) return false;
      c->view = bridge->view;
      c->source_x = bridge->clip.left;
      c->source_y = bridge->clip.top;
      bridge->cap = c;
      update_gui_window(c);
      update_worker_editor(c);
    }
  }
  if (bridge->placed && bridge->cap && bridge->direct) KillTimer(hwnd, 1);
  return true;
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
    const auto transient = xcb_icccm_get_wm_transient_for(connection, window);
    if (window == owner && !known_owner) known_owner = window_is_visible(connection, window);
    owner = XCB_NONE;
    xcb_icccm_get_wm_transient_for_reply(connection, transient, &owner, NULL);
    if (owner)
    {
      window = owner;
      continue;
    }
    window = window_parent(connection, window);
  }
  return NULL;
}

static void on_popup_mapped(xcb_window_t w)
{
  const xcb_setup_t *setup = xcb_get_setup(wm_connection());
  const uint32_t client = w & ~setup->resource_id_mask;
  const xcb_setup_t *worker = s_menu_worker ? xcb_get_setup(s_menu_worker->connection) : NULL;
  if (client == setup->resource_id_base || (worker && client == worker->resource_id_base)) return;
  for (const auto &kv : g_bridges)
  {
    XWaylandBridge *b = kv.val;
    if (b->frame == w || b->parent == w) return;
    if (b->placed && b->view && !b->cap) try_create_plugin(kv.key);
  }
  xcb_get_window_attributes_cookie_t attributes_request = xcb_get_window_attributes(wm_connection(), w);
  xcb_query_tree_cookie_t tree_request = xcb_query_tree(wm_connection(), w);
  xcb_get_window_attributes_reply_t *attributes =
      xcb_get_window_attributes_reply(wm_connection(), attributes_request, NULL);
  xcb_query_tree_reply_t *tree = xcb_query_tree_reply(wm_connection(), tree_request, NULL);
  const bool top_level = tree && tree->parent == swell_xcb_screen(wm_connection())->root;
  free(tree);
  if (!attributes || attributes->map_state != XCB_MAP_STATE_VIEWABLE ||
      attributes->_class != XCB_WINDOW_CLASS_INPUT_OUTPUT || !top_level)
  {
    free(attributes);
    return;
  }
  const bool override_redirect = attributes->override_redirect;
  free(attributes);

  bool known_owner = false;
  if (Capture *owner = find_window_owner(w, known_owner))
  {
    handle_new_window(w, owner, override_redirect);
    return;
  }

  if (known_owner) return;

  Capture *active = g_active_capture;
  if (!active)
    for (const auto &kv : g_captures)
    {
      Capture *c = kv.val;
      PopupParent parent;
      if (c->hwnd && c->view &&
          swell_wayland_popup_parent(c->view, parent) &&
          swell_xwl_last_press(parent.seat) == parent.editor)
      {
        active = c;
        break;
      }
    }

  const bool toplevel = !override_redirect && g_wm->can_close(w) &&
      g_wm->window_type(w, false) == XWaylandWM::NORMAL;
  if (active && (active->hwnd || !toplevel) &&
      g_wm->owns_window(w, active->gui_win))
  {
    handle_new_window(w, active, override_redirect);
    return;
  }

  for (auto &kv : g_captures)
  {
    Capture *cand = kv.val;
    if ((!cand->hwnd && toplevel) || cand == active) continue;
    if (g_wm->owns_window(w, cand->gui_win))
    {
      handle_new_window(w, cand, override_redirect);
      return;
    }
  }

  if (active && active->hwnd && g_wm->owns_window(w, active->gui_win, true))
    handle_new_window(w, active, override_redirect);
  else if (toplevel && !window_shape_empty(wm_connection(), w))
  {
    Capture *c = new Capture;
    c->connection = wm_connection();
    c->frame_win = c->parent_win = c->gui_win = w;
    g_captures.Insert(w, c);
    c->worker_editor.gui = c->worker_editor.plugin = w;
    c->worker_editor.dialogs = &c->worker_dialogs;
    swell_wayland_popup_parent(NULL, c->worker_editor.parent);
    if (!s_menu_worker || !s_menu_worker->request(MenuWorker::UPDATE, w, c->worker_editor) ||
        !handle_new_window(w, c, false)) cleanup_capture(c);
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

void XWaylandWM::handle_bridge_event(xcb_generic_event_t *ev, xcb_window_t container)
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
    if (!c->view_buttons && g_active_capture != c) return;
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
  if (type == XCB_KEY_PRESS || type == XCB_KEY_RELEASE)
  {
    const auto *key = (xcb_key_press_event_t *)ev;
    if (ev->response_type & 0x80)
    {
      for (const auto &item : g_bridges)
        if (item.val->parent == key->event)
        {
          swell_wayland_view_return_key(item.val->view, key->detail, key->state, type == XCB_KEY_PRESS);
          break;
        }
    }
    else
    {
      Capture *c = key->event == support_win_ ? find_capture(g_atomic_int_get(&menu_owner)) :
          g_captures.Get(key->event);
      if (c && c->gui_win && worker_has_window(c))
        forward_key(c->connection, c->gui_win, key->detail, key->state, type == XCB_KEY_PRESS);
    }
    return;
  }
  if (dnd_catcher_ &&
      ((type == XCB_MAP_NOTIFY && ((xcb_map_notify_event_t *)ev)->window == dnd_catcher_) ||
          (type == XCB_UNMAP_NOTIFY && ((xcb_unmap_notify_event_t *)ev)->window == dnd_catcher_) ||
          (type == XCB_CLIENT_MESSAGE && ((xcb_client_message_event_t *)ev)->window == dnd_catcher_)))
    return;

  if (g_cursor_event_base >= 0 && type == g_cursor_event_base + XCB_XFIXES_CURSOR_NOTIFY)
  {
    for (const auto &item : g_bridges) update_view_cursor(item.val->view);
    return;
  }

  if (type == XCB_PROPERTY_NOTIFY)
  {
    xcb_property_notify_event_t *property = (xcb_property_notify_event_t *)ev;
    if (property->atom == atoms_._XEMBED_INFO)
    {
      Capture *c = find_capture(property->window);
      if (c && c->plugin_win == property->window) update_xembed(c);
    }
    return;
  }

  if (type == XCB_CLIENT_MESSAGE)
  {
    xcb_client_message_event_t *message = (xcb_client_message_event_t *)ev;
    if (message->type == atoms_.surface_id && message->format == 32)
    {
      for (const auto &kv : g_bridges)
        if (kv.val->frame == message->window)
        {
          if (kv.val->surface_id != message->data.data32[0]) swell_xwl_detach(kv.val->direct);
          kv.val->surface_id = message->data.data32[0];
          attach_direct_editor(kv.val);
          break;
        }
    }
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
      if (c->plugin_win != window ||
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
      bridge->cap = NULL;
      cleanup_capture(c);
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
      update_worker_editor(c);
      return;
    }
  }

  if (type != XCB_MAP_NOTIFY && type != XCB_UNMAP_NOTIFY) return;
  Capture *c = find_capture(((xcb_map_notify_event_t *)ev)->window);
  if (c && c->hwnd) return;
  if (type == XCB_MAP_NOTIFY) on_popup_mapped(((xcb_map_notify_event_t *)ev)->window);
  else if (c) cleanup_capture(c);
}

bool xw_bridge_dismiss_popups()
{
  if (!s_menu_worker || !g_atomic_int_get(&menu_owner)) return false;
  return s_menu_worker->request(MenuWorker::DISMISS);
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
    if (c->plugin_win == (xcb_window_t)g_atomic_int_get(&menu_owner) &&
        c->plugin_win && capture_owned_by(c, hwnd)) return true;
  }
  return false;
}

bool xw_bridge_close_owned(HWND hwnd)
{
  bool any = false;
  for (auto &kv : g_captures)
  {
    Capture *c = kv.val;
    if (!capture_owned_by(c, hwnd)) continue;
    if (s_menu_worker && worker_has_window(c))
    {
      s_menu_worker->request(MenuWorker::CLOSE, c->plugin_win);
      any = true;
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
  const xcb_query_extension_reply_t *randr = xcb_get_extension_data(wm_connection(), &xcb_randr_id);
  if (randr && randr->present)
  {
    g_randr_event = randr->first_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY;
    xcb_randr_select_input(wm_connection(), swell_xcb_screen(wm_connection())->root,
        XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);
  }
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
  swell_xwl_detach(bridge->direct);
  Capture *c = bridge->cap;
  if (c)
  {
    forget_worker_editor(c);
    send_button_releases(c->connection, c->view_buttons);
    set_editor_buttons(c, 0);
    xcb_flush(c->connection);
  }
  if (bridge->view) swell_wayland_view_destroy(bridge->view);
  bridge->view = NULL;
  bridge->placed = false;
  if (c) c->view = NULL;
}

static void xw_destroy(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge) return;
  g_source_destroy(bridge->event_source);
  g_source_unref(bridge->event_source);
  KillTimer(hwnd, 1);
  KillTimer(hwnd, 1010);
  swell_xwl_detach(bridge->direct);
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
    xcb_flush(bridge->connection);
    xcb_disconnect(bridge->connection);
  }
  hwnd->m_private_data = 0;
  g_bridges.Delete(hwnd);
  delete bridge;
}

static void xwayland_disconnected()
{
  while (g_bridges.GetSize()) xw_destroy(g_bridges.begin()->key);
  while (g_captures.GetSize()) cleanup_capture(g_captures.Enumerate(0));
  stop_worker();
  swell_xwl_stop();
}

static void xw_size(HWND hwnd)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge || bridge->external_gl) return;
  HWND top = hwnd->m_parent;
  while (top && !top->m_oswindow) top = top->m_parent;
  if (!top || !IsWindowVisible(hwnd))
  {
    detach_view(bridge);
    return;
  }

  RECT rect, r;
  if (!swell_wayland_view_bounds(hwnd, top, rect, r) || g_bridges.Get(hwnd) != bridge || bridge->external_gl)
    return;
  const int width = wdl_max(rect.right - rect.left, 1), height = wdl_max(rect.bottom - rect.top, 1);
  const bool empty = r.right <= r.left || r.bottom <= r.top;
  if (bridge->host != top)
  {
    detach_view(bridge);
    bridge->host = top;
  }
  const bool create = !empty && !bridge->view;
  if (create)
  {
    bridge->view = swell_wayland_view_create(hwnd, &r);
    bridge->monitor_bounds = capture_monitor(bridge);
  }
  if (!empty && bridge->view)
  {
    const bool fit = (r.right < rect.right || r.bottom < rect.bottom) &&
        fits_monitor(bridge->monitor_bounds, width, height);
    swell_wayland_view_move(bridge->view, r, fit ? &rect : NULL, bridge->direct);
  }
  RECT clip = r;
  OffsetRect(&clip, -rect.left, -rect.top);
  const bool clip_changed = memcmp(&clip, &bridge->clip, sizeof(clip)) != 0;
  bridge->clip = clip;
  if (empty && bridge->cap && bridge->cap->view_buttons)
  {
    send_button_releases(bridge->connection, bridge->cap->view_buttons);
    set_editor_buttons(bridge->cap, 0);
    xcb_flush(bridge->connection);
  }
  if (bridge->view) swell_wayland_view_show(bridge->view, !empty && IsWindowVisible(hwnd));
  const bool changed = bridge->width != width || bridge->height != height;
  Capture *c = bridge->cap;
  if (create || changed || clip_changed) place_container(bridge, width, height, clip);
  if (c)
  {
    c->view = bridge->view;
    c->source_x = bridge->clip.left;
    c->source_y = bridge->clip.top;
    if (empty) forget_worker_editor(c);
    else update_worker_editor(c);
  }
  attach_direct_editor(bridge);
  bridge->placed = empty || (bridge->view && swell_wayland_view_surface(bridge->view));
  bridge->width = width;
  bridge->height = height;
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
    case WM_KILLFOCUS:
      if (Capture *c = capture_for_hwnd(hwnd))
      {
        if (!g_wm || worker_has_window(c)) break;
        const xcb_window_t focus = input_focus_in(c->connection, c->parent_win);
        if (focus && focus != c->parent_win)
        {
          xcb_set_input_focus(c->connection, XCB_INPUT_FOCUS_PARENT, g_wm->host_focus_window(), XCB_CURRENT_TIME);
          xcb_flush(c->connection);
        }
      }
      break;
    case WM_TIMER:
      if (wParam == 1) try_create_plugin(hwnd);
      else if (wParam == 1010)
      {
        RECT r;
        GetClientRect(hwnd, &r);
        XWaylandBridge *bridge = g_bridges.Get(hwnd);
        if (!bridge) break;
        if (r.right > 0 && r.bottom > 0 && !xcb_connection_has_error(bridge->connection))
        {
          xcb_connection_t *conn = bridge->connection;
          xcb_window_t child = first_child(conn, bridge->parent);
          if (!child) break;
          const RECT limits = window_size_limits(conn, child);
          const int width = max(r.right, limits.left), height = max(r.bottom, limits.top);
          resize_x_window(conn, child, limits.right ? min(width, limits.right) : width,
              limits.bottom ? min(height, limits.bottom) : height);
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
  const auto fixes = xcb_xfixes_query_version(connection, 5, 0);
  const auto randr = xcb_randr_query_version(connection, 1, 5);
  const auto xkb = xcb_xkb_use_extension(connection, 1, 0);
  free(xcb_xfixes_query_version_reply(connection, fixes, NULL));
  free(xcb_randr_query_version_reply(connection, randr, NULL));
  free(xcb_xkb_use_extension_reply(connection, xkb, NULL));
  xcb_screen_t *screen = swell_xcb_screen(connection);
  const int width = wdl_max(rect->right - rect->left, 1), height = wdl_max(rect->bottom - rect->top, 1);
  const xcb_window_t frame = xcb_generate_id(connection), container = xcb_generate_id(connection);
  const uint32_t attributes[] = {screen->white_pixel, XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE};
  const int step = swell_wayland_xwayland_buffer_scale();
  xcb_create_window(connection, XCB_COPY_FROM_PARENT, frame, screen->root, 0, 0, step, step, 0,
      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL);
  xcb_create_window(connection, XCB_COPY_FROM_PARENT, container, frame, 0, 0, width, height, 0,
      XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT,
      XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, attributes);
  xcb_icccm_wm_hints_t hints = {};
  xcb_icccm_wm_hints_set_input(&hints, false);
  xcb_icccm_set_wm_hints(connection, frame, &hints);
  g_wm->set_wm_state(connection, frame, WM_STATE_NORMAL);
  start_worker();
  xcb_map_window(connection, container);
  xcb_map_window(connection, frame);
  const uint32_t override_redirect = true;
  xcb_change_window_attributes(connection, frame, XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
  xcb_flush(connection);
  HWND hwnd = new HWND__(parent, 0, rect, NULL, true, xw_bridge_proc);
  hwnd->m_classname = bridge_class_name;
  XWaylandBridge *bridge = new XWaylandBridge();
  bridge->connection = connection;
  bridge->event_source = watch_xcb_connection(connection, container);
  bridge->parent = container;
  bridge->frame = frame;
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
  if (!bridge->width)
  {
    const RECT clip = {0, 0, width, height};
    place_container(bridge, width, height, clip);
  }
  SetTimer(hwnd, 1, 100, NULL);
  hwnd->Release();
  return hwnd;
}

bool xw_bridge_key_wanted_by_host(HWND hwnd, uint32_t code, unsigned state)
{
  XWaylandBridge *bridge = g_bridges.Get(hwnd);
  if (!bridge || bridge->external_gl) return false;
  Capture *c = bridge->cap;
  if (c && worker_has_window(c)) return false;
  void *hook = GetProp(hwnd, "SWELL_XBRIDGE_KBHOOK_CHECK");
  HWND parent = hook ? GetParent(hwnd) : NULL;
  if (!parent) return false;
  if (input_focus_in(bridge->connection, bridge->parent)) return false;
  hwnd->Retain();
  const bool handled = SendMessage(parent, (UINT)(INT_PTR)hook, code, state) != 0;
  const bool valid = !hwnd->m_hashaddestroy && g_bridges.Get(hwnd) == bridge && GetFocus() == hwnd;
  hwnd->Release();
  return handled || !valid;
}

bool xw_bridge_forward_key(HWND hwnd, uint32_t code, unsigned state, bool down)
{
  auto bridge = g_bridges.Get(hwnd);
  if (bridge != NULL && bridge->external_gl) return false;
  Capture *c = capture_for_hwnd(hwnd);
  if (!c || !c->connection) return false;
  if (c->monitor_pending) xw_bridge_update_monitor(c->hwnd);
  xcb_window_t target = input_focus_in(c->connection, c->parent_win);
  if (!target || target == c->parent_win) target = c->gui_win ? c->gui_win : c->plugin_win;
  if (!target) return false;
  if (down && c->worker_editor.gui)
    swell_xwl_record_press(c->worker_editor.parent.editor, c->worker_editor.parent.seat, swell_wayland_input_serial());
  forward_key(c->connection, target, code, state, down);
  return true;
}
