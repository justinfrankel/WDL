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


#ifndef SWELL_PROVIDED_BY_APP

#include "swell.h"

//#define SWELL_GDK_IMPROVE_WINDOWRECT // does not work yet (gdk_window_get_frame_extents() does not seem to be sufficiently reliable)

#ifdef SWELL_TARGET_GDK

#include "swell-internal.h"
#include "swell-platform.h"
#include <gdk/gdk.h>
#include <gdk/gdkkeysyms.h>
#include <gdk/gdkx.h>
#ifdef SWELL_SUPPORT_GTK
#include <gtk/gtk.h>
#endif
#include <limits.h>
#include "swell-dlggen.h"
#include "../wdlcstring.h"
#include "../wdlutf8.h"


#if !defined(SWELL_TARGET_GDK_NO_CURSOR_HACK)
  #define SWELL_TARGET_GDK_CURSORHACK
#endif

#include <X11/extensions/XInput2.h>

#include <X11/Xlib-xcb.h>
#include <xcb/xcb_icccm.h>
#include <xcb/xinput.h>

#include <xcb/xcb.h>
#include <stdlib.h>

#include <GL/gl.h>
#include <GL/glx.h>

#if SWELL_TARGET_GDK == 3
extern "C" {
  typedef struct _GdkMonitor GdkMonitor;
  GdkMonitor *gdk_display_get_primary_monitor(GdkDisplay *) __attribute__((weak));
  void gdk_drag_drop_done(GdkDragContext *, gboolean) __attribute__((weak));
  int gdk_monitor_get_scale_factor(GdkMonitor *) __attribute__((weak));
  void gdk_set_allowed_backends(const gchar *) __attribute__((weak));
  void gdk_x11_display_set_window_scale(GdkDisplay *, gint) __attribute__((weak));
}
#endif

#ifdef SWELL_RUNTIME_IMPORTS
#define SWELL_DEFINE_IMPORTS
#include <gdk-imports.h>
#undef SWELL_DEFINE_IMPORTS
#endif

static inline bool swell_xcb_translate(xcb_connection_t *connection, xcb_window_t source,
    xcb_window_t destination, int x, int y, int *out_x, int *out_y)
{
    xcb_translate_coordinates_reply_t *reply = xcb_translate_coordinates_reply(connection,
        xcb_translate_coordinates(connection, source, destination, x, y), NULL);
    if (!reply) return false;
    *out_x = reply->dst_x;
    *out_y = reply->dst_y;
    const bool same_screen = reply->same_screen;
    free(reply);
    return same_screen;
}

static guint32 _gdk_x11_window_get_desktop(GdkWindow *window)
{
  if (!window || !gdk_x11_screen_supports_net_wm_hint(gdk_window_get_screen(window),
      gdk_atom_intern_static_string("_NET_WM_DESKTOP"))) return 0;
  xcb_connection_t *connection = XGetXCBConnection(GDK_WINDOW_XDISPLAY(window));
  xcb_get_property_reply_t *reply = xcb_get_property_reply(connection,
      xcb_get_property(connection, false, GDK_WINDOW_XID(window),
          gdk_x11_get_xatom_by_name_for_display(gdk_window_get_display(window), "_NET_WM_DESKTOP"),
          XCB_ATOM_CARDINAL, 0, 1), NULL);
  const guint32 desktop = reply && reply->format == 32 && reply->value_len ?
      *(uint32_t*)xcb_get_property_value(reply) : 0;
  free(reply);
  return desktop;
}

static void _gdk_x11_window_move_to_desktop(GdkWindow *window, guint32 desktop)
{
  if (!window || !gdk_x11_screen_supports_net_wm_hint(gdk_window_get_screen(window),
      gdk_atom_intern_static_string("_NET_WM_DESKTOP"))) return;
  xcb_connection_t *connection = XGetXCBConnection(GDK_WINDOW_XDISPLAY(window));
  xcb_client_message_event_t event = {};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.window = GDK_WINDOW_XID(window);
  event.type = gdk_x11_get_xatom_by_name_for_display(gdk_window_get_display(window), "_NET_WM_DESKTOP");
  event.format = 32;
  event.data.data32[0] = desktop;
  event.data.data32[1] = 1;
  xcb_send_event(connection, false, GDK_WINDOW_XID(gdk_screen_get_root_window(gdk_window_get_screen(window))),
      XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY, (const char*)&event);
  xcb_flush(connection);
}

// for m_oswindow_private
#define PRIVATE_NEEDSHOW 1 

#ifndef SWELL_WINDOWSKEY_GDK_MASK
#define  SWELL_WINDOWSKEY_GDK_MASK GDK_MOD4_MASK
#endif

static int SWELL_gdk_active; // -1 fail, 1=GDK, 2=GTK+ loaded, 3=GTK+ falied
static GdkEvent *s_cur_evt;
static GList *s_program_icon_list;

static GdkWindow *swell_dragsrc_osw;
static DWORD swell_dragsrc_timeout_start;
static HWND swell_dragsrc_hwnd;
static DWORD swell_lastMessagePos;
static const char *swell_dragsrc_fn;

static int gdk_options;
#define OPTION_KEEP_OWNED_ABOVE 1
#define OPTION_OWNED_TASKLIST 2
#define OPTION_BORDERLESS_OVERRIDEREDIRECT 4
#define OPTION_BORDERLESS_DIALOG 8
#define OPTION_ALLOW_MAYBE_INACTIVE 16
#define OPTION_FULLSCREEN_FOR_OWNER_WINDOWS 32
#define OPTION_FULLSCREEN_DYNAMIC 64
#define OPTION_XWAYLAND_SESSION 0x20000000
#define OPTIONS_READ 0x40000000

static HWND s_ddrop_hwnd;
static POINT s_ddrop_pt;

static HWND s_ddrop_forward_last_hwnd; // last top level window, which receives events from the drag source
static Window s_ddrop_forward_last_target; // plug-in window we're sending XdndEnter etc to
static Window s_ddrop_forward_last_container; // bridged container window, we receive notifications back from s_ddrop_forward_last_target
static Window s_ddrop_forward_last_source; // external source of drag/drop, gets sent XdndStatus/XdndFinished, from s_ddrop_forward_last_hwnd->m_oswindow
static DWORD s_ddrop_forward_last_source_time; // last time source was known to be valid, treat as invalid after some small interval (10s?)
static bool s_ddrop_forward_last_has_dropped;

static GdkDragContext *s_ddrop_defer_finish; // defer gdk_drop_finish until after we converted the type
static DWORD s_ddrop_defer_finish_until;
static void cleanup_dragctx()
{
  if (s_ddrop_defer_finish)
  {
    gdk_drop_finish(s_ddrop_defer_finish,TRUE,GDK_CURRENT_TIME);
    g_object_unref(s_ddrop_defer_finish);
    s_ddrop_defer_finish = NULL;
  }
}

static int s_cursor_vis_cnt;

static HCURSOR s_last_cursor;
static HCURSOR s_last_setcursor;
static GdkWindow *s_last_setcursor_oswnd;

static void *g_swell_touchptr; // last GDK touch sequence
static void *g_swell_touchptr_wnd; // last window of touch sequence, for forcing end of sequence on destroy

static bool g_swell_mouse_relmode;
static int g_swell_mouse_relmode_curpos_x;
static int g_swell_mouse_relmode_curpos_y;


//// clipboard state
static HANDLE s_clipboard_getstate; // currently retrieving data/format via req_clipboard() (either GetClipboardData() or EnumClipboardFormats(0))
static GdkAtom s_clipboard_getstate_fmt;

static WDL_PtrSet<UINT> s_clipboard_enumstate; // populated on first EnumClipboardFormats() call, or by SetClipboardData()

struct clip_fmt {
  const char *str;
  GdkAtom atom;
};
static WDL_TypedBuf<clip_fmt> s_clip_fmts; // mapping of UINT clipboard types, offset by 1 (s_clip_fmts.Get()[0] is CF_TEXT=1, etc)

static HWND s_clip_hwnd;
static GdkWindow *s_clipboard_window;

// clipboard data added by SetClipboardData():
static WDL_TypedBuf<GdkAtom> s_clipboard_setstate; // stored as separate lists so we can easily pass to properties
static WDL_TypedBuf<HANDLE> s_clipboard_setstate_data;

static bool s_clipboard_written; // has clipboard data been written-to since opening

static void swell_gdkEventHandler(GdkEvent *event, gpointer data);

static int s_last_desktop;
static UINT_PTR s_deactivate_timer;
static guint32 s_force_window_time;
static bool swell_app_is_inactive;

int swell_is_app_inactive_gdk()
{
  return swell_app_is_inactive ? 1 : (gdk_options&OPTION_ALLOW_MAYBE_INACTIVE) && s_deactivate_timer!=0 ? -1 : 0;
}

static void update_menubar_activations()
{
  if (g_swell_ctheme.menubar_bg == g_swell_ctheme.menubar_bg_inactive &&
      g_swell_ctheme.menubar_text == g_swell_ctheme.menubar_text_inactive) return;

  HWND h = SWELL_topwindows;
  while (h)
  {
    if (h->m_oswindow && h->m_menu)
    {
      DrawMenuBar(h);
    }
    h=h->m_next;
  }
}

static void on_activate(guint32 ftime)
{
  s_force_window_time = ftime;
  swell_app_is_inactive=false;
  HWND h = SWELL_topwindows; 
  while (h)
  {
    if (h->m_oswindow)
    {
      if (h->m_israised)
        gdk_window_set_keep_above((GdkWindow *)h->m_oswindow,TRUE);

      if (!h->m_enabled) 
        gdk_window_set_accept_focus((GdkWindow *)h->m_oswindow,FALSE);
    }

    PostMessage(h,WM_ACTIVATEAPP,1,0);
    h=h->m_next;
  }
  s_last_desktop=0;
  s_force_window_time = 0;

  update_menubar_activations();
}

void swell_oswindow_reactivate_app_gdk(const char *)
{
  if (swell_app_is_inactive)
  {
    SWELL_focused_oswindow=NULL;
    on_activate(GDK_CURRENT_TIME);
  }
}

static void on_deactivate()
{
  swell_app_is_inactive=true;
  HWND lf = swell_oswindow_to_hwnd(SWELL_focused_oswindow);
  s_last_desktop = lf && lf->m_oswindow ? _gdk_x11_window_get_desktop((GdkWindow *)lf->m_oswindow)+1 : 0;

  HWND h = SWELL_topwindows; 
  while (h)
  {
    if (h->m_oswindow)
    {
      if (h->m_israised)
        gdk_window_set_keep_above((GdkWindow *)h->m_oswindow,FALSE);
      if (!h->m_enabled) 
        gdk_window_set_accept_focus((GdkWindow *)h->m_oswindow,TRUE); // allow the user to activate app by clicking
    }
    PostMessage(h,WM_ACTIVATEAPP,0,0);
    h=h->m_next;
  }
  swell_on_toplevel_raise(NULL);
  DestroyPopupMenus();
}

void swell_oswindow_destroy_spare_gdk(SWELL_OSWINDOW window)
{
  gdk_window_destroy((GdkWindow *)window);
}

void swell_oswindow_destroy_gdk(HWND hwnd)
{
  if (hwnd && hwnd->m_oswindow)
  {
    if (SWELL_focused_oswindow == hwnd->m_oswindow) SWELL_focused_oswindow = NULL;
    if (g_swell_touchptr && g_swell_touchptr_wnd == hwnd->m_oswindow)
      g_swell_touchptr = NULL;
    gdk_window_destroy((GdkWindow *)hwnd->m_oswindow);
    hwnd->m_oswindow=NULL;
#ifdef SWELL_LICE_GDI
    delete hwnd->m_backingstore;
    hwnd->m_backingstore=0;
#endif

    if (swell_app_is_inactive)
    {
      HWND h = SWELL_topwindows;
      while (h)
      {
        if (h->m_oswindow) break;
        h = h->m_next;
      }
      if (!h) on_activate(10); // arbitrary old timestamp that is nonzero
    }
  }
}
void swell_oswindow_update_text_gdk(HWND hwnd)
{
  if (hwnd && hwnd->m_oswindow)
  {
    gdk_window_set_title((GdkWindow *)hwnd->m_oswindow, (char*)hwnd->m_title.Get());
  }
}

static xcb_window_t get_x11_first_child(xcb_connection_t *connection, xcb_window_t xid);

void swell_oswindow_focus_gdk(HWND hwnd)
{
  if (!hwnd)
  {
    SWELL_focused_oswindow = NULL;
    update_menubar_activations();
    return;
  }

  while (hwnd && !hwnd->m_oswindow) hwnd=hwnd->m_parent;
  if (hwnd && !swell_app_is_inactive)
  {
    bool force = false;
    if (SWELL_focused_oswindow == hwnd->m_oswindow && !(gdk_options & OPTION_XWAYLAND_SESSION))
    {
      // verify we already have focus
      GdkDisplay *display = gdk_window_get_display((GdkWindow *)hwnd->m_oswindow);
      Display *dpy = gdk_x11_display_get_xdisplay(display);
      xcb_connection_t *connection = XGetXCBConnection(dpy);
      xcb_get_input_focus_reply_t *reply = xcb_get_input_focus_reply(connection, xcb_get_input_focus(connection), NULL);
      xcb_window_t cf = reply ? reply->focus : XCB_NONE;
      free(reply);
      if (!cf || (cf != GDK_WINDOW_XID((GdkWindow *)hwnd->m_oswindow) &&
                  cf != get_x11_first_child(connection,GDK_WINDOW_XID((GdkWindow *)hwnd->m_oswindow))))
      {
#ifdef _DEBUG
        printf("swell-generic-gdk: our window (%d) was marked as focused, however another window (%d) was reported focused via XGetInputFocus(), correcting.\n",
            (int)GDK_WINDOW_XID((GdkWindow *)hwnd->m_oswindow), (int)cf);
#endif
        // some other window actually has focus, we missed a notification, apparently, correct this
        force = true;
      }
    }

    gdk_window_raise((GdkWindow *)hwnd->m_oswindow);

    if (force || hwnd->m_oswindow != SWELL_focused_oswindow)
    {
      SWELL_focused_oswindow = hwnd->m_oswindow;
      gdk_window_focus((GdkWindow *)hwnd->m_oswindow,GDK_CURRENT_TIME);

      if (force || hwnd->m_style == WS_CHILD || (!(hwnd->m_style & WS_CAPTION) && (gdk_options&OPTION_BORDERLESS_OVERRIDEREDIRECT)))
      {
        // WS_CHILD is used by menus to force override redirect
        // if override redirect, gdk_window_focus() uses_NET_ACTIVE_WINDOW, but xfce4/plasma do not set focus properly
        if (!(gdk_options & OPTION_XWAYLAND_SESSION) &&
            gdk_x11_screen_supports_net_wm_hint(gdk_window_get_screen((GdkWindow *)hwnd->m_oswindow), gdk_atom_intern_static_string("_NET_ACTIVE_WINDOW")))
        {
          GdkDisplay *display = gdk_window_get_display((GdkWindow *)hwnd->m_oswindow);
          Display *dpy = gdk_x11_display_get_xdisplay(display);
          xcb_connection_t *connection = XGetXCBConnection(dpy);
          xcb_discard_reply(connection, xcb_set_input_focus_checked(connection,
              XCB_INPUT_FOCUS_NONE, GDK_WINDOW_XID((GdkWindow *)hwnd->m_oswindow), XCB_CURRENT_TIME).sequence);
          xcb_flush(connection);
        }
      }
      update_menubar_activations();
    }
  }
}

void swell_recalcMinMaxInfo_gdk(HWND hwnd)
{
  if (!hwnd || !hwnd->m_oswindow || !(hwnd->m_style & WS_CAPTION)) return;

  MINMAXINFO mmi;
  memset(&mmi,0,sizeof(mmi));
  if (hwnd->m_style & WS_THICKFRAME)
  {
    mmi.ptMinTrackSize.x = 20;
    mmi.ptMaxSize.x = mmi.ptMaxTrackSize.x = 16384;
    mmi.ptMinTrackSize.y = 20;
    mmi.ptMaxSize.y = mmi.ptMaxTrackSize.y = 16384;
    hwnd->Retain();
    SendMessage(hwnd,WM_GETMINMAXINFO,0,(LPARAM)&mmi);
    const bool destroyed = hwnd->m_hashaddestroy != 0;
    hwnd->Release();
    if (destroyed) return;
  }
  else
  {
    RECT r=hwnd->m_position;
    mmi.ptMinTrackSize.x = mmi.ptMaxSize.x = mmi.ptMaxTrackSize.x = r.right-r.left;
    mmi.ptMinTrackSize.y = mmi.ptMaxSize.y = mmi.ptMaxTrackSize.y = r.bottom-r.top;
  }

  GdkGeometry h;
  memset(&h,0,sizeof(h));
  h.max_width= mmi.ptMaxSize.x;
  h.max_height= mmi.ptMaxSize.y;
  h.min_width= mmi.ptMinTrackSize.x;
  h.min_height= mmi.ptMinTrackSize.y;
  gdk_window_set_geometry_hints((GdkWindow *)hwnd->m_oswindow,&h,(GdkWindowHints) ((hwnd->m_has_had_position ? GDK_HINT_POS : 0) | GDK_HINT_MIN_SIZE | GDK_HINT_MAX_SIZE));
}

#if defined(SWELL_SUPPORT_GTK) || defined(SWELL_TARGET_WAYLAND)
static gboolean (*swell_gtk_init_check)(int *argc, char ***argv);
static void (*swell_gtk_main_do_event)(GdkEvent *);
#endif
#ifdef SWELL_SUPPORT_GTK
static GtkIMContext *swell_ime_context;
static gboolean (*swell_gtk_im_context_filter_keypress)(GtkIMContext *context, GdkEventKey *event);
static void (*swell_gtk_im_context_set_cursor_location)(GtkIMContext *, const GdkRectangle *);
static GtkIMContext *(*swell_gtk_im_multicontext_new)(void);
static void (*swell_gtk_im_context_set_client_window)(GtkIMContext *context, GdkWindow *window);
static void (*swell_gtk_im_context_get_preedit_string)(GtkIMContext *, gchar **, PangoAttrList **, gint *);
static void (*swell_gtk_im_context_focus_in)(GtkIMContext *);
static void (*swell_gtk_im_context_focus_out)(GtkIMContext *);
static void (*swell_gtk_im_context_set_surrounding)(GtkIMContext *context,  const gchar *text, gint len, gint cursor_index);

static void ime_commit_cb(GtkIMContext *, const gchar *str, gpointer)
{
  swell_ime_commit(str);
}

static void ime_preedit_changed_cb(GtkIMContext *context, gpointer)
{
  if (!swell_gtk_im_context_get_preedit_string) return;
  gchar *text = NULL;
  PangoAttrList *attrs = NULL;
  gint cursor = 0;
  swell_gtk_im_context_get_preedit_string(context, &text, &attrs, &cursor);
  swell_ime_preedit(text, cursor);
  g_free(text);
  if (attrs) pango_attr_list_unref(attrs);
}

static void ime_preedit_end_cb(GtkIMContext *, gpointer)
{
  swell_ime_preedit(NULL, 0);
}

static gboolean ime_retrieve_surrounding_cb(GtkIMContext *context, gpointer)
{
  const char *text;
  int cursor, anchor;
  if (!swell_gtk_im_context_set_surrounding || !swell_ime_get_surrounding(&text, &cursor, &anchor)) return false;
  swell_gtk_im_context_set_surrounding(context, text, strlen(text), cursor);
  return true;
}

static gboolean ime_delete_surrounding_cb(GtkIMContext *, int offset, int n_chars, gpointer)
{
  return swell_ime_delete_surrounding_chars(offset, n_chars);
}

void swell_oswindow_ime_focus_gdk(HWND hwnd)
{
  if (!hwnd)
  {
    if (swell_ime_context)
    {
      swell_gtk_im_context_focus_out(swell_ime_context);
      swell_gtk_im_context_set_client_window(swell_ime_context, NULL);
    }
    return;
  }
  static bool one_try;
  if (!swell_ime_context && swell_gtk_im_multicontext_new && !one_try)
  {
    one_try = true;
    swell_ime_context = swell_gtk_im_multicontext_new();
    if (swell_ime_context)
    {
      g_signal_connect(swell_ime_context, "commit", G_CALLBACK(ime_commit_cb), NULL);
      g_signal_connect(swell_ime_context, "preedit-changed", G_CALLBACK(ime_preedit_changed_cb), NULL);
      g_signal_connect(swell_ime_context, "preedit-end", G_CALLBACK(ime_preedit_end_cb), NULL);
      if (swell_gtk_im_context_set_surrounding)
      {
        g_signal_connect(swell_ime_context, "retrieve-surrounding", G_CALLBACK(ime_retrieve_surrounding_cb), NULL);
        g_signal_connect(swell_ime_context, "delete-surrounding", G_CALLBACK(ime_delete_surrounding_cb), NULL);
      }
    }
  }
  while (hwnd && !hwnd->m_oswindow) hwnd = hwnd->m_parent;
  if (swell_ime_context && hwnd)
  {
    swell_gtk_im_context_set_client_window(swell_ime_context, (GdkWindow *)hwnd->m_oswindow);
    swell_gtk_im_context_focus_in(swell_ime_context);
  }
}

void swell_oswindow_ime_update_gdk(HWND, HWND, const RECT *caret, const char *, int, int)
{
  if (!swell_ime_context) return;
  if (swell_gtk_im_context_set_cursor_location)
  {
    GdkRectangle rect = { caret->left, caret->top, caret->right - caret->left, caret->bottom - caret->top };
    swell_gtk_im_context_set_cursor_location(swell_ime_context, &rect);
  }
}

#else
void swell_oswindow_ime_focus_gdk(HWND) { }
void swell_oswindow_ime_update_gdk(HWND, HWND, const RECT *, const char *, int, int) { }

#endif

#if SWELL_TARGET_GDK == 3
static char *use_gdk_x11_backend()
{
  char *backend = g_strdup(getenv("GDK_BACKEND"));
  setenv("GDK_BACKEND", "x11", 1);
  return backend;
}

static void restore_gdk_backend(char *backend)
{
  if (backend)
  {
    setenv("GDK_BACKEND", backend, 1);
    g_free(backend);
  }
  else unsetenv("GDK_BACKEND");
}
#endif

#if defined(SWELL_SUPPORT_GTK) || defined(SWELL_TARGET_WAYLAND)
bool SWELL_load_gtk_gdk(void)
{
  if (SWELL_gdk_active != 1 && (!swell_platform_is_wayland() || SWELL_gdk_active)) return SWELL_gdk_active == 2;

#ifdef SWELL_TARGET_WAYLAND
  if (swell_platform_is_wayland())
  {
#ifdef SWELL_RUNTIME_IMPORTS
    if (!swell_load_gdk()) return false;
#endif
    const char *name = getenv("DISPLAY");
    if (!name || !*name) return false;
    SWELL_gdk_active = 3;
    char *backend = use_gdk_x11_backend();
    GdkDisplay *display = gdk_display_get_default();
    if (!display || !GDK_IS_X11_DISPLAY(display) || strcmp(gdk_display_get_name(display), name))
    {
      XInitThreads();
      if (gdk_set_allowed_backends) gdk_set_allowed_backends("x11");
      display = gdk_display_open(name);
      if (display) gdk_display_manager_set_default_display(gdk_display_manager_get(), display);
    }
    restore_gdk_backend(backend);
    if (!display) { SWELL_gdk_active = 0; return false; }
  }
#endif

  if (dlopen("libgtk-3.so.0",RTLD_NOW|RTLD_GLOBAL) || dlopen("libgtk+-3.so.0",RTLD_NOW|RTLD_GLOBAL))
  {
    *(void **)&swell_gtk_init_check = dlsym(RTLD_DEFAULT,"gtk_init_check");
    *(void **)&swell_gtk_main_do_event = dlsym(RTLD_DEFAULT,"gtk_main_do_event");
#ifdef SWELL_SUPPORT_GTK
    *(void **)&swell_gtk_im_context_filter_keypress = dlsym(RTLD_DEFAULT,"gtk_im_context_filter_keypress");
    *(void **)&swell_gtk_im_context_set_cursor_location = dlsym(RTLD_DEFAULT, "gtk_im_context_set_cursor_location");
    *(void **)&swell_gtk_im_multicontext_new = dlsym(RTLD_DEFAULT, "gtk_im_multicontext_new");
    *(void **)&swell_gtk_im_context_set_client_window = dlsym(RTLD_DEFAULT, "gtk_im_context_set_client_window");
    *(void **)&swell_gtk_im_context_get_preedit_string = dlsym(RTLD_DEFAULT, "gtk_im_context_get_preedit_string");
    *(void **)&swell_gtk_im_context_focus_in = dlsym(RTLD_DEFAULT, "gtk_im_context_focus_in");
    *(void **)&swell_gtk_im_context_focus_out = dlsym(RTLD_DEFAULT, "gtk_im_context_focus_out");
    *(void **)&swell_gtk_im_context_set_surrounding = dlsym(RTLD_DEFAULT, "gtk_im_context_set_surrounding");
#endif
  }

  if (swell_gtk_init_check && swell_gtk_main_do_event)
  {
    int argc = 1;
    char buf[32];
    strcpy(buf,"blah");
    char *argv[1] = { buf };
    char **argvv = argv;

    void (*disable_setlocale)(void);
    *(void **)&disable_setlocale = dlsym(RTLD_DEFAULT, "gtk_disable_setlocale");
    if (disable_setlocale) disable_setlocale();

    SWELL_gdk_active = swell_gtk_init_check(&argc,&argvv) ? 2 : 3;
    if (SWELL_gdk_active == 3)
      printf("swell-generic-gdk: GTK+ requested but initialization failed.\n");
    else
      printf("swell-generic-gdk: initialized GTK+ on request.\n");
    if (!swell_platform_is_wayland()) gdk_event_handler_set(swell_gdkEventHandler,NULL,NULL);
  }
  else
  {
    printf("swell-generic-gdk: GTK+ requested but not found\n");
    swell_gtk_main_do_event = NULL;
    swell_gtk_init_check = NULL;
#ifdef SWELL_SUPPORT_GTK
    swell_gtk_im_context_set_cursor_location = NULL;
    swell_gtk_im_context_filter_keypress = NULL;
    swell_gtk_im_context_set_client_window = NULL;
    swell_gtk_im_multicontext_new = NULL;
    swell_gtk_im_context_get_preedit_string = NULL;
    swell_gtk_im_context_focus_in = NULL;
    swell_gtk_im_context_focus_out = NULL;
    swell_gtk_im_context_set_surrounding = NULL;
#endif
    SWELL_gdk_active = 3;
  }
  return SWELL_gdk_active == 2;
}
#endif

bool swell_gdk_init(int *argc, char ***argv)
{
  if (!SWELL_gdk_active) 
  {
#ifdef SWELL_RUNTIME_IMPORTS
    if (!swell_load_gdk()) return false;
#endif
    XInitThreads();
#if SWELL_TARGET_GDK == 3
    char *backend = use_gdk_x11_backend();
    if (gdk_set_allowed_backends)
      gdk_set_allowed_backends("x11");
#endif

    SWELL_gdk_active = gdk_init_check(argc,argv) ? 1 : -1;
#if SWELL_TARGET_GDK == 3
    restore_gdk_backend(backend);
    if (SWELL_gdk_active > 0 && !GDK_IS_X11_DISPLAY(gdk_display_get_default())) SWELL_gdk_active = -1;
#endif
    if (SWELL_gdk_active > 0)
    {
      char buf[1024];
      GetModuleFileName(NULL,buf,sizeof(buf));
      WDL_remove_filepart(buf);
      lstrcatn(buf,"/Resources/main.png",sizeof(buf));
      GdkPixbuf *pb = gdk_pixbuf_new_from_file(buf,NULL);
      if (!pb)
      {
        strcpy(buf+strlen(buf)-3,"ico");
        pb = gdk_pixbuf_new_from_file(buf,NULL);
      }
      if (pb) s_program_icon_list = g_list_append(s_program_icon_list,pb);

      gdk_event_handler_set(swell_gdkEventHandler,NULL,NULL);
    }
  }
  return SWELL_gdk_active > 0;
}

#ifdef SWELL_LICE_GDI
class LICE_CairoBitmap : public LICE_IBitmap
{
public:
  LICE_CairoBitmap() : m_surf(NULL) { }
  virtual ~LICE_CairoBitmap() { if (m_surf) cairo_surface_destroy(m_surf); }

  // LICE_IBitmap interface
  virtual LICE_pixel *getBits() { return m_surf ? (LICE_pixel *)cairo_image_surface_get_data(m_surf) : NULL; }
  virtual int getWidth() { return m_surf ? cairo_image_surface_get_width(m_surf) : 0; }
  virtual int getHeight() { return m_surf ? cairo_image_surface_get_height(m_surf) : 0; }
  virtual int getRowSpan() { return m_surf ? cairo_image_surface_get_stride(m_surf) / 4 : 0; }
  virtual bool resize(int w, int h)
  {
    if (w <= 0 || h <= 0) w = h = 0;
    if (w == getWidth() && h == getHeight()) return false;
    const int stride = cairo_format_stride_for_width(CAIRO_FORMAT_RGB24, w);
    const WDL_INT64 size = (WDL_INT64)stride * h + LICE_MEMBITMAP_ALIGNAMT;
    if (stride < 0 || size > INT_MAX) return false;
    void *data = malloc((size_t)size);
    if (!data) return false;
    unsigned char *bits = (unsigned char *)(((UINT_PTR)data + LICE_MEMBITMAP_ALIGNAMT) & ~(UINT_PTR)LICE_MEMBITMAP_ALIGNAMT);
    cairo_surface_t *surface = cairo_image_surface_create_for_data(bits, CAIRO_FORMAT_RGB24, w, h, stride);
    static cairo_user_data_key_t key;
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS ||
        cairo_surface_set_user_data(surface, &key, data, free) != CAIRO_STATUS_SUCCESS)
    {
      cairo_surface_destroy(surface);
      free(data);
      return false;
    }
    if (m_surf) cairo_surface_destroy(m_surf);
    m_surf = surface;
    return true;
  }
  virtual INT_PTR Extended(int id, void *data)
  {
    return id == 0xca140 && !data ? (INT_PTR)m_surf : 0;
  }
private:
  cairo_surface_t *m_surf;
};

class LICE_CairoBitmapView : public LICE_WrapperBitmap
{
public:
  LICE_CairoBitmapView(LICE_IBitmap &bitmap)
    : LICE_WrapperBitmap(bitmap.getWidth() > 0 && bitmap.getHeight() > 0 ? bitmap.getBits() : NULL,
        bitmap.getWidth(), bitmap.getHeight(), bitmap.getRowSpan(), bitmap.isFlipped()),
      m_surface((cairo_surface_t *)bitmap.Extended(0xca140, NULL))
  {
    if (m_surface)
    {
      cairo_surface_reference(m_surface);
      cairo_surface_flush(m_surface);
    }
  }
  virtual ~LICE_CairoBitmapView() { if (m_surface) cairo_surface_destroy(m_surface); }
  virtual INT_PTR Extended(int id, void *data)
  {
    return id == 0xca140 && !data ? (INT_PTR)m_surface : 0;
  }
private:
  cairo_surface_t *m_surface;
};

LICE_IBitmap *swell_oswindow_acquire_bitmap_gdk(LICE_IBitmap *bitmap, int x, int y, int w, int h)
{
  LICE_SubBitmap clipped(bitmap, x, y, w, h);
  return new LICE_CairoBitmapView(clipped);
}

void swell_oswindow_release_bitmap_gdk(HWND hwnd, LICE_IBitmap *bitmap, const RECT *dirty)
{
  cairo_surface_t *surface = bitmap ? (cairo_surface_t *)bitmap->Extended(0xca140, NULL) : NULL;
  if (surface && dirty)
  {
    cairo_surface_mark_dirty(surface);
    if (hwnd && hwnd->m_oswindow && hwnd->m_backingstore &&
        hwnd->m_backingstore->Extended(0xca140, NULL) == (INT_PTR)surface &&
        dirty->left < dirty->right && dirty->top < dirty->bottom)
    {
      GdkRectangle area = { dirty->left, dirty->top, dirty->right-dirty->left, dirty->bottom-dirty->top };
      gdk_window_begin_paint_rect((GdkWindow *)hwnd->m_oswindow, &area);
      cairo_t *cr = gdk_cairo_create((GdkWindow *)hwnd->m_oswindow);
      cairo_set_source_surface(cr, surface, 0, 0);
      cairo_paint(cr);
      cairo_destroy(cr);
      gdk_window_end_paint((GdkWindow *)hwnd->m_oswindow);
    }
  }
  delete bitmap;
}
#endif

static int swell_gdk_option(const char *name, const char *defstr, int defv)
{
  char buf[64];
  GetPrivateProfileString(".swell",name,"",buf,sizeof(buf),"");
  if (!buf[0]) WritePrivateProfileString(".swell",name,defstr,"");
  if (buf[0] >= '0' && buf[0] <= '9') return atoi(buf);
  return defv;
}

static void init_options()
{
  if (!gdk_options)
  {
    gdk_options = OPTIONS_READ;
    const char *wayland_display = getenv("WAYLAND_DISPLAY");
    if (wayland_display && *wayland_display) gdk_options |= OPTION_XWAYLAND_SESSION;

    if (swell_gdk_option("gdk_owned_windows_keep_above", "auto (default is 1)",1))
      gdk_options|=OPTION_KEEP_OWNED_ABOVE;

    if (swell_gdk_option("gdk_owned_windows_in_tasklist", "auto (default is 0)",0))
      gdk_options|=OPTION_OWNED_TASKLIST;

    switch (swell_gdk_option("gdk_instant_menubar_inactivation", "auto (default is 1 if on Wayland, otherwise 0)",-1))
    {
      case -1:
        if (!(gdk_options & OPTION_XWAYLAND_SESSION)) break;
        // fall through
      case 1:
        gdk_options|=OPTION_ALLOW_MAYBE_INACTIVE;
      break;
    }

    switch (swell_gdk_option("gdk_borderless_window_mode", "auto (default is 1=dialog hint. 2=override redirect. 0=normal hint)", 1))
    {
      case 1: gdk_options|=OPTION_BORDERLESS_DIALOG; break;
      case 2: gdk_options|=OPTION_BORDERLESS_OVERRIDEREDIRECT; break;
      default: break;
    }

    const char *wmname = gdk_x11_screen_get_window_manager_name(gdk_screen_get_default());
    switch (swell_gdk_option("gdk_fullscreen_for_owner_windows", "auto (default is 1 on kwin, otherwise 0)",-1))
    {
      case -1:
        if (!wmname || strnicmp(wmname,"KWin",4)) break;
        // fall through
      case 1:
        gdk_options |= OPTION_FULLSCREEN_FOR_OWNER_WINDOWS;
      break;
    }
    switch (swell_gdk_option("gdk_fullscreen_dynamic","auto (default is 1 on kwin, otherwise 0)",-1))
    {
      case -1:
        if (!wmname || strnicmp(wmname,"KWin",4)) break;
        // fall through
      case 1:
        gdk_options |= OPTION_FULLSCREEN_DYNAMIC;
      break;

    }
  }
  
}

static void swell_hide_owned_windows_transient(HWND hwnd)
{
  if ((gdk_options&OPTION_KEEP_OWNED_ABOVE) && hwnd->m_owned_list)
  {
    HWND l = SWELL_topwindows;
    while (l)
    {
      if (l->m_oswindow && l->m_owner == hwnd && l->m_visible)
        gdk_window_hide((GdkWindow *)l->m_oswindow);
      l = l->m_next;
    }
  }
}

static void swell_set_owned_windows_transient(HWND hwnd, bool do_create)
{
  if ((gdk_options&OPTION_KEEP_OWNED_ABOVE) && hwnd->m_owned_list)
  {
    WDL_PtrList<void> raiselist;
    HWND l = SWELL_topwindows;
    while (l)
    {
      if (l->m_owner == hwnd && l->m_visible)
      {
        if (l->m_oswindow) raiselist.Add(l->m_oswindow);
        else if (do_create) swell_oswindow_manage_gdk(l,false);
      }
      l = l->m_next;
    }
    for (int x = raiselist.GetSize()-1; x>=0; x--)
    {
      GdkWindow *r = (GdkWindow *)raiselist.Get(x);
      gdk_window_set_transient_for(r,(GdkWindow *)hwnd->m_oswindow);
      gdk_window_show_unraised(r);
    }
  }
}



bool IsModalDialogBox(HWND);

void swell_oswindow_manage_gdk(HWND hwnd, bool wantfocus)
{
  if (!hwnd) return;

  bool isVis = hwnd->m_oswindow != NULL;
  bool wantVis = !hwnd->m_parent && hwnd->m_visible;

  if (isVis != wantVis)
  {
    if (!wantVis) 
    {
      RECT r;
      GetWindowRect_gdk(hwnd,&r);
      swell_hide_owned_windows_transient(hwnd);
      swell_oswindow_destroy_gdk(hwnd);
      hwnd->m_position = r;
    }
    else 
    {
      if (SWELL_gdk_active > 0)
      {
        init_options();

        GdkWindow *transient_for=NULL;
        if (hwnd->m_owner && (gdk_options&OPTION_KEEP_OWNED_ABOVE))
        {
          HWND own = hwnd->m_owner;
          while (own->m_parent && !own->m_oswindow) own=own->m_parent;

          if (!own->m_oswindow)
          { 
            if (!IsModalDialogBox(hwnd)) return; // defer

            // if a modal window, parent to any owner up the chain
            while (own->m_owner && !own->m_oswindow)
            {
              own = own->m_owner;
              while (own->m_parent && !own->m_oswindow) own=own->m_parent;
            }
          }
          transient_for = (GdkWindow *)own->m_oswindow;
        }

        RECT r = hwnd->m_position;
        GdkWindowAttr attr={0,};
        attr.title = (char *)hwnd->m_title.Get();
        attr.event_mask = GDK_ALL_EVENTS_MASK;
#if SWELL_TARGET_GDK == 3
        attr.event_mask &= ~GDK_POINTER_MOTION_HINT_MASK;
#endif
        attr.x = r.left;
        attr.y = r.top;
        attr.width = r.right-r.left;
        attr.height = r.bottom-r.top;
        attr.wclass = GDK_INPUT_OUTPUT;
        const char *appname = g_swell_appname;
        attr.wmclass_name = (gchar*)appname;
        attr.wmclass_class = (gchar*)appname;
        attr.window_type = GDK_WINDOW_TOPLEVEL;
        if (GetProp(hwnd,"SWELLGdkAlphaChannel"))
          attr.visual = gdk_screen_get_rgba_visual(gdk_screen_get_default());
        hwnd->m_oswindow = gdk_window_new(NULL,&attr,GDK_WA_X|GDK_WA_Y|(appname?GDK_WA_WMCLASS:0)|(attr.visual ? GDK_WA_VISUAL : 0));
 
        if (hwnd->m_oswindow)
        {
          if (hwnd->m_exstyle & WS_EX_TRANSPARENT) swell_oswindow_update_exstyle_gdk(hwnd);
          bool override_redirect=false;
          const bool modal = DialogBoxIsActive() == hwnd;

          if (!(hwnd->m_style & WS_CAPTION)) 
          {
            // WS_CHILD is used by menus to force override redirect
            if (hwnd->m_style != WS_CHILD && !(gdk_options&OPTION_BORDERLESS_OVERRIDEREDIRECT))
            {
              if (transient_for)
                gdk_window_set_transient_for((GdkWindow *)hwnd->m_oswindow,transient_for);
              gdk_window_set_type_hint((GdkWindow *)hwnd->m_oswindow, (gdk_options&OPTION_BORDERLESS_DIALOG) ? GDK_WINDOW_TYPE_HINT_DIALOG : GDK_WINDOW_TYPE_HINT_NORMAL);
              gdk_window_set_decorations((GdkWindow *)hwnd->m_oswindow,(GdkWMDecoration) 0);
            }
            else
            {
              gdk_window_set_override_redirect((GdkWindow *)hwnd->m_oswindow,true);
              override_redirect=true;
            }
            if (!SWELL_topwindows || 
                (SWELL_topwindows==hwnd && !hwnd->m_next)) wantfocus=true;
          }
          else 
          {
            GdkWindowTypeHint type_hint = GDK_WINDOW_TYPE_HINT_NORMAL;
            GdkWMDecoration decor = (GdkWMDecoration) (GDK_DECOR_ALL | GDK_DECOR_MENU);

            if (!(hwnd->m_style&WS_THICKFRAME))
              decor = (GdkWMDecoration) (GDK_DECOR_BORDER|GDK_DECOR_TITLE|GDK_DECOR_MINIMIZE);

            if (transient_for)
            {
              gdk_window_set_transient_for((GdkWindow *)hwnd->m_oswindow,transient_for);
              if (modal)
                gdk_window_set_modal_hint((GdkWindow *)hwnd->m_oswindow,true);
            }

            if (modal) type_hint = GDK_WINDOW_TYPE_HINT_DIALOG;

            gdk_window_set_type_hint((GdkWindow *)hwnd->m_oswindow,type_hint);
            gdk_window_set_decorations((GdkWindow *)hwnd->m_oswindow,decor);
          }

          if (s_force_window_time)
            gdk_x11_window_set_user_time((GdkWindow *)hwnd->m_oswindow,s_force_window_time);

          if (!wantfocus || swell_app_is_inactive)
            gdk_window_set_focus_on_map((GdkWindow *)hwnd->m_oswindow,false);

#ifdef SWELL_LICE_GDI
          if (!hwnd->m_backingstore) hwnd->m_backingstore = new LICE_CairoBitmap;
#endif
          if (!override_redirect)
          {
            if (s_program_icon_list) 
              gdk_window_set_icon_list((GdkWindow *)hwnd->m_oswindow,s_program_icon_list);
          }
          if (hwnd->m_owner && !(gdk_options&OPTION_OWNED_TASKLIST) && !override_redirect)
          {
            gdk_window_set_skip_taskbar_hint((GdkWindow *)hwnd->m_oswindow,true);
          }
          else if (hwnd->m_style == WS_CHILD) 
          {
            // hack: parentless visible window with WS_CHILD set will 
            // not appear in taskbar
            gdk_window_set_skip_taskbar_hint((GdkWindow *)hwnd->m_oswindow,true);
          }

          if (hwnd->m_israised && !swell_app_is_inactive)
            gdk_window_set_keep_above((GdkWindow *)hwnd->m_oswindow,TRUE);

          gdk_window_register_dnd((GdkWindow *)hwnd->m_oswindow);

          if (hwnd->m_oswindow_fullscreen)
            gdk_window_fullscreen((GdkWindow *)hwnd->m_oswindow);

          if (!swell_app_is_inactive && !s_force_window_time)
            gdk_window_show((GdkWindow *)hwnd->m_oswindow);
          else
            gdk_window_show_unraised((GdkWindow *)hwnd->m_oswindow);

          if (s_last_desktop>0)
            _gdk_x11_window_move_to_desktop((GdkWindow *)hwnd->m_oswindow,s_last_desktop-1);

          if (!hwnd->m_oswindow_fullscreen)
          {
            swell_oswindow_resize_gdk(hwnd->m_oswindow,hwnd->m_has_had_position?3:2,r);
            swell_oswindow_postresize_gdk(hwnd,r);
          }

          swell_set_owned_windows_transient(hwnd, true);
        }
      }
    }
  }
  if (wantVis) swell_oswindow_update_text_gdk(hwnd);
}

void swell_oswindow_maximize_gdk(HWND hwnd, bool wantmax) // false=restore
{
  if (WDL_NORMALLY(hwnd && hwnd->m_oswindow))
  {
    if (wantmax)
      gdk_window_maximize((GdkWindow *)hwnd->m_oswindow);
    else
      gdk_window_unmaximize((GdkWindow *)hwnd->m_oswindow);
  }
}

#if SWELL_TARGET_GDK == 2
  #define DEF_GKY(x) GDK_##x
#else
  #define DEF_GKY(x) GDK_KEY_##x
#endif

static guint swell_gdkConvertKey(guint key, bool *extended)
{
  switch(key)
  {
#define DEF_GK2(h, v)  \
    case DEF_GKY(h): *extended = true; return (v);  \
    case DEF_GKY(KP_##h): return (v);

    DEF_GK2(Home,VK_HOME)
    DEF_GK2(End,VK_END)
    DEF_GK2(Up, VK_UP)
    DEF_GK2(Down, VK_DOWN)
    DEF_GK2(Left, VK_LEFT)
    DEF_GK2(Right, VK_RIGHT)
    DEF_GK2(Page_Up, VK_PRIOR)
    DEF_GK2(Page_Down, VK_NEXT)
    DEF_GK2(Insert,VK_INSERT)
    DEF_GK2(Delete, VK_DELETE)

#undef DEF_GK2
    case DEF_GKY(KP_Enter): *extended = true; return VK_RETURN;
    case DEF_GKY(Return): return VK_RETURN;

    case DEF_GKY(Escape): return VK_ESCAPE;
    case DEF_GKY(BackSpace): return VK_BACK;
    case DEF_GKY(ISO_Left_Tab):
    case DEF_GKY(Tab): return VK_TAB;
    case DEF_GKY(F1): return VK_F1;
    case DEF_GKY(F2): return VK_F2;
    case DEF_GKY(F3): return VK_F3;
    case DEF_GKY(F4): return VK_F4;
    case DEF_GKY(F5): return VK_F5;
    case DEF_GKY(F6): return VK_F6;
    case DEF_GKY(F7): return VK_F7;
    case DEF_GKY(F8): return VK_F8;
    case DEF_GKY(F9): return VK_F9;
    case DEF_GKY(F10): return VK_F10;
    case DEF_GKY(F11): return VK_F11;
    case DEF_GKY(F12): return VK_F12;
    case DEF_GKY(KP_0): return VK_NUMPAD0;
    case DEF_GKY(KP_1): return VK_NUMPAD1;
    case DEF_GKY(KP_2): return VK_NUMPAD2;
    case DEF_GKY(KP_3): return VK_NUMPAD3;
    case DEF_GKY(KP_4): return VK_NUMPAD4;
    case DEF_GKY(KP_5): return VK_NUMPAD5;
    case DEF_GKY(KP_6): return VK_NUMPAD6;
    case DEF_GKY(KP_7): return VK_NUMPAD7;
    case DEF_GKY(KP_8): return VK_NUMPAD8;
    case DEF_GKY(KP_9): return VK_NUMPAD9;
    case DEF_GKY(KP_Multiply): return VK_MULTIPLY;
    case DEF_GKY(KP_Add): return VK_ADD;
    case DEF_GKY(KP_Separator): return VK_SEPARATOR;
    case DEF_GKY(KP_Subtract): return VK_SUBTRACT;
    case DEF_GKY(KP_Decimal): return VK_DECIMAL;
    case DEF_GKY(KP_Divide): return VK_DIVIDE;
    case DEF_GKY(Num_Lock): return VK_NUMLOCK;
    case DEF_GKY(KP_Begin): return VK_SELECT;
  }
  return 0;
}

LRESULT SWELL_SendMouseMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, int x_root, int y_root);


static GdkAtom utf8atom() 
{
  static GdkAtom tmp;
  if (!tmp) tmp = gdk_atom_intern_static_string("UTF8_STRING");
  return tmp;
}
static GdkAtom tgtatom() 
{
  static GdkAtom tmp;
  if (!tmp) tmp = gdk_atom_intern_static_string("TARGETS");
  return tmp;
}
static GdkAtom atomatom()
{
  static GdkAtom tmp;
  if (!tmp) tmp = gdk_atom_intern_static_string("ATOM");
  return tmp;
}
static GdkAtom urilistatom() 
{
  static GdkAtom tmp;
  if (!tmp) tmp = gdk_atom_intern_static_string("text/uri-list");
  return tmp;
}

static bool atom_from_clipboard_type(int type, GdkAtom *atom)
{
  type--;
  if (type < 0 || type >= s_clip_fmts.GetSize()) return false;
  *atom = s_clip_fmts.Get()[type].atom;
  return true;
}

static UINT clipboard_type_from_atom(GdkAtom atom)
{
  for (int x = 0; x < s_clip_fmts.GetSize(); x++)
    if (s_clip_fmts.Get()[x].atom == atom) return x+1;
  return 0;
}

static HANDLE *find_clipboard_setstate(GdkAtom a)
{
  for (int x = 0; x < s_clipboard_setstate.GetSize(); x ++)
    if (s_clipboard_setstate.Get()[x] == a)
      return s_clipboard_setstate_data.Get() + x;
  return NULL;
}


static void OnSelectionRequestEvent(GdkEventSelection *b)
{
  if (b->window != swell_dragsrc_osw && b->window != s_clipboard_window) return;
  //printf("got sel req %s\n",gdk_atom_name(b->target));
  GdkAtom prop=GDK_NONE;

  if (swell_dragsrc_osw && b->window == swell_dragsrc_osw)
  {
    if (swell_dragsrc_hwnd)
    {
      if (b->target == tgtatom())
      {
        prop = b->property;
        GdkAtom list[] = { urilistatom() };
#if SWELL_TARGET_GDK == 2
        GdkWindow *pw = gdk_window_lookup(b->requestor);
        if (!pw) pw = gdk_window_foreign_new(b->requestor);
#else
        GdkWindow *pw = b->requestor;
#endif
        if (pw)
          gdk_property_change(pw,prop,GDK_SELECTION_TYPE_ATOM,32, GDK_PROP_MODE_REPLACE,(guchar*)list,(int) (sizeof(list)/sizeof(list[0])));
      }
      SendMessage(swell_dragsrc_hwnd,WM_USER+100,(WPARAM)b,(LPARAM)&prop);
    }
  }
  else if (s_clipboard_setstate.GetSize())
  {
    if (b->target == tgtatom())
    {
      prop = b->property;
#if SWELL_TARGET_GDK == 2
      GdkWindow *pw = gdk_window_lookup(b->requestor);
      if (!pw) pw = gdk_window_foreign_new(b->requestor);
#else
      GdkWindow *pw = b->requestor;
#endif
      if (pw)
        gdk_property_change(pw,prop,GDK_SELECTION_TYPE_ATOM,32, GDK_PROP_MODE_REPLACE,(guchar*)s_clipboard_setstate.Get(), (int) s_clipboard_setstate.GetSize());
    }
    else 
    {
      const GdkAtom sf = b->target == GDK_TARGET_STRING ? utf8atom() : b->target;
      HANDLE *state = find_clipboard_setstate(sf);

      if (state)
      {
        prop = b->property;
        int len = GlobalSize(*state);
        guchar *ptr = (guchar*)*state;

        WDL_FastString str;
        if (sf == utf8atom())
        {
          const char *rd = (const char *)*state;
          while (*rd)
          {
            if (!strncmp(rd,"\r\n",2))
            {
              str.Append("\n");
              rd+=2;
            }
            else
              str.Append(rd++,1);
          }
          ptr = (guchar *)str.Get();
          len = str.GetLength();
        }
        else if (sf == urilistatom())
        {
          if (len > (int)sizeof(DROPFILES))
          {
            DROPFILES *hdr = (DROPFILES *)ptr;
            if (WDL_NORMALLY(hdr->pFiles < (DWORD)len) &&
                WDL_NORMALLY(!hdr->fWide) // todo deal with UTF-16
            )
            {
              const char *rd = (const char *)ptr;
              DWORD rdo = hdr->pFiles;
              while (rdo < (DWORD)len && rd[rdo])
              {
                const char *fn = rd + rdo;
                rdo += strlen(rd+rdo)+1;
                str.Append("file://");
                while (*fn)
                {
                  if (isalnum_safe(*fn) || *fn == '.' || *fn == '_' || *fn == '-' || *fn == '/' || *fn == '#')
                    str.Append(fn,1);
                  else
                    str.AppendFormatted(8,"%%%02x",*(unsigned char *)fn);
                  fn++;
                }
                str.Append("\r\n");
              }
            }
          }

          ptr = (guchar *)str.Get();
          len = str.GetLength();
        }

#if SWELL_TARGET_GDK == 2
        GdkWindow *pw = gdk_window_lookup(b->requestor);
        if (!pw) pw = gdk_window_foreign_new(b->requestor);
#else
        GdkWindow *pw = b->requestor;
#endif
        if (pw)
          gdk_property_change(pw,prop,b->target,8, GDK_PROP_MODE_REPLACE,ptr,len);
      }
    }
  }
  gdk_selection_send_notify(b->requestor,b->selection,b->target,prop,GDK_CURRENT_TIME);
}

static void OnExposeEvent(GdkEventExpose *exp)
{
  HWND hwnd = swell_oswindow_to_hwnd(exp->window);
  if (!hwnd) return;

#ifdef SWELL_LICE_GDI
  RECT r,cr;

  // don't use GetClientRect(),since we're getting it pre-NCCALCSIZE etc

  cr.left=cr.top=0;
  cr.right = hwnd->m_position.right - hwnd->m_position.left;
  cr.bottom = hwnd->m_position.bottom - hwnd->m_position.top;

  r.left = exp->area.x; 
  r.top=exp->area.y; 
  r.bottom=r.top+exp->area.height; 
  r.right=r.left+exp->area.width;

  if (!hwnd->m_backingstore) hwnd->m_backingstore = new LICE_CairoBitmap;

  bool forceref = hwnd->m_backingstore->resize(cr.right-cr.left,cr.bottom-cr.top);
  if (forceref) r = cr;

  cairo_surface_t *surface = (cairo_surface_t *)hwnd->m_backingstore->Extended(0xca140, NULL);
  if (!surface) return;
  cairo_surface_reference(surface);
  cairo_surface_flush(surface);
  LICE_WrapperBitmap bitmap((LICE_pixel *)cairo_image_surface_get_data(surface),
      cairo_image_surface_get_width(surface), cairo_image_surface_get_height(surface),
      cairo_image_surface_get_stride(surface) / 4, false);
  LICE_SubBitmap tmpbm(&bitmap,r.left,r.top,r.right-r.left,r.bottom-r.top);
  if (tmpbm.getWidth() > 0 && tmpbm.getHeight() > 0)
  {
    void SWELL_internalLICEpaint(HWND, LICE_IBitmap *, int, int, bool);
    const GdkWindow *window = (GdkWindow *)hwnd->m_oswindow;
    hwnd->Retain();
    SWELL_internalLICEpaint(hwnd, &tmpbm, r.left, r.top, forceref);
    cairo_surface_mark_dirty(surface);
    const bool valid = !hwnd->m_hashaddestroy && hwnd->m_oswindow == window &&
      hwnd->m_backingstore && hwnd->m_backingstore->Extended(0xca140, NULL) == (INT_PTR)surface;
    hwnd->Release();
    if (valid)
    {
      GdkRectangle rrr={r.left,r.top,r.right-r.left,r.bottom-r.top};
      gdk_window_begin_paint_rect(exp->window, &rrr);
      cairo_t *crc = gdk_cairo_create(exp->window);
      cairo_set_source_surface(crc, surface, 0, 0);
      cairo_paint(crc);
      cairo_destroy(crc);
      gdk_window_end_paint(exp->window);
    }
  }
  cairo_surface_destroy(surface);
#endif
}

static void OnConfigureEvent(GdkEventConfigure *cfg)
{
  HWND hwnd = swell_oswindow_to_hwnd(cfg->window);
  if (!hwnd) return;
  int flag=0;
  if (cfg->x != hwnd->m_position.left || 
      cfg->y != hwnd->m_position.top || 
      !hwnd->m_has_had_position)
  {
    flag|=1;
    hwnd->m_has_had_position = true;
  }
  if (cfg->width != hwnd->m_position.right-hwnd->m_position.left || 
      cfg->height != hwnd->m_position.bottom - hwnd->m_position.top) flag|=2;
  hwnd->m_position.left = cfg->x;
  hwnd->m_position.top = cfg->y;
  hwnd->m_position.right = cfg->x + cfg->width;
  hwnd->m_position.bottom = cfg->y + cfg->height;
  hwnd->Retain();
  if (flag&1) SendMessage(hwnd,WM_MOVE,0,0);
  if (flag&2) SendMessage(hwnd,WM_SIZE,hwnd->m_is_maximized ? SIZE_MAXIMIZED : SIZE_RESTORED,0);
  if (!hwnd->m_hashaddestroy && hwnd->m_oswindow && (hwnd->m_style & WS_THICKFRAME))
    swell_recalcMinMaxInfo_gdk(hwnd);
  hwnd->Release();
}

static void OnWindowStateEvent(GdkEventWindowState *evt)
{
  HWND hwnd = swell_oswindow_to_hwnd(evt->window);
  if (!hwnd) return;

  if (evt->changed_mask & GDK_WINDOW_STATE_MAXIMIZED)
  {
    hwnd->m_is_maximized = (evt->new_window_state & GDK_WINDOW_STATE_MAXIMIZED)!=0;
    SendMessage(hwnd,WM_SIZE,
        (evt->new_window_state & GDK_WINDOW_STATE_MAXIMIZED) ? SIZE_MAXIMIZED : SIZE_RESTORED, 0);
  }
}

#ifndef GDK_KEY_dead_greek
#define GDK_KEY_dead_greek 0xfe8c
#endif
#define IS_DEAD_KEY(x) ((x) >= DEF_GKY(dead_grave) && (x) <= GDK_KEY_dead_greek)

#include "gtkimcontextsimpleseqs.h"

static guint find_compose_sequence_compact(const guint16 *state, int state_size) // returns 0 if sequence not found, 1 if partial match, otherwise unicode character
{
  WDL_ASSERT(state_size > 0);

  const int max_seq_len = 5;
  if (WDL_NOT_NORMALLY(state_size > max_seq_len)) return 0;

  const int index_size = 30, index_stride = 6;
  const guint16 fc = state[0];
  const guint16 *index = gtk_compose_seqs_compact;

  int x;
  for (x = 0; x < index_size && index[0] != fc; x ++, index += index_stride);
  if (x == index_size) return 0;
  if (!--state_size) return 1;
  state++;

  x = index[1];
  for (int l = 2; l < index_stride; l ++)
  {
    const int mv = index[l];
    const int sl = l-1;
    while (x < mv)
    {
      WDL_ASSERT(x >= index_stride * index_size);
      WDL_ASSERT(x < (int) (sizeof(gtk_compose_seqs_compact) / sizeof(gtk_compose_seqs_compact[0])));
      // gtk_compose_seqs_compact+x is the remaining sequence
      if (state_size <= sl && !memcmp(state,gtk_compose_seqs_compact+x,state_size*sizeof(state[0])))
      {
        return state_size == sl ? gtk_compose_seqs_compact[x + sl] : 1;
      }
      x += l;
    }
  }

  return 0;
}

static guint find_compose_sequence_alg(const guint16 *state, int state_size) // returns 0 if sequence not found, 1 if partial match, otherwise unicode character
{
  if (state_size < 2) return state_size==1 && IS_DEAD_KEY(state[0]) ? 1 : 0;
  int i;
  for (i = 0; i < state_size && IS_DEAD_KEY(state[i]); i++);
  if (i != state_size-1) return 0; // must be all dead keys + one non-dead

  gunichar uc = gdk_keyval_to_unicode(state[state_size-1]);
  if (!g_unichar_isalpha(uc)) return 0;

  // this is borrowed from GTK+'s impl
  GString *input = g_string_sized_new(4 * state_size);
  g_string_append_unichar(input, uc);
  while (--i >= 0)
  {
    switch (state[i])
    {
#define CASE(keysym, unicode) case DEF_GKY(dead_##keysym): g_string_append_unichar(input, unicode); break
      CASE (grave, 0x0300);
      CASE (acute, 0x0301);
      CASE (circumflex, 0x0302);
      case GDK_KEY_dead_tilde:
        if (g_unichar_get_script (uc) == G_UNICODE_SCRIPT_GREEK)
          g_string_append_unichar (input, 0x342); /* combining perispomeni */
        else
          g_string_append_unichar (input, 0x303); /* combining tilde */
        break;
      CASE (macron, 0x0304);
      CASE (breve, 0x0306);
      CASE (abovedot, 0x0307);
      CASE (diaeresis, 0x0308);
      CASE (abovering, 0x30A);
      CASE (hook, 0x0309);
      CASE (doubleacute, 0x030B);
      CASE (caron, 0x030C);
      CASE (cedilla, 0x0327);
      CASE (ogonek, 0x0328);      /* Legacy use for dasia, 0x314.*/
      CASE (iota, 0x0345);
      CASE (voiced_sound, 0x3099);        /* Per Markus Kuhn keysyms.txt file. */
      CASE (semivoiced_sound, 0x309A);    /* Per Markus Kuhn keysyms.txt file. */
      CASE (belowdot, 0x0323);
      CASE (horn, 0x031B);        /* Legacy use for psili, 0x313 (or 0x343). */
      CASE (stroke, 0x335);
      CASE (abovecomma, 0x0313);  /* Equivalent to psili */
      CASE (abovereversedcomma, 0x0314);   /* Equivalent to dasia */
      CASE (doublegrave, 0x30F);
      CASE (belowring, 0x325);
      CASE (belowmacron, 0x331);
      CASE (belowcircumflex, 0x32D);
      CASE (belowtilde, 0x330);
      CASE (belowbreve, 0x32e);
      CASE (belowdiaeresis, 0x324);
      CASE (invertedbreve, 0x32f);
      CASE (belowcomma, 0x326);
#ifdef GDK_KEY_dead_longsolidusoverlay // requires a particularly recent GTK+3, I guess
      CASE (lowline, 0x332);
      CASE (aboveverticalline, 0x30D);
      CASE (belowverticalline, 0x329);
      CASE (longsolidusoverlay, 0x338);
#endif
      CASE (a, 0x363);
      CASE (A, 0x363);
      CASE (e, 0x364);
      CASE (E, 0x364);
      CASE (i, 0x365);
      CASE (I, 0x365);
      CASE (o, 0x366);
      CASE (O, 0x366);
      CASE (u, 0x367);
      CASE (U, 0x367);
      CASE (small_schwa, 0x1DEA);
      CASE (capital_schwa, 0x1DEA);
#undef CASE
      default:
        g_string_append_unichar (input, gdk_keyval_to_unicode(state[i]));
      break;
    }
  }
  char *nfc = g_utf8_normalize(input->str, input->len, G_NORMALIZE_NFC);

  int rv = 0;
  if (nfc) wdl_utf8_parsechar(nfc,&rv);

  g_string_free(input, TRUE);
  g_free(nfc);

  return rv;
}

static guint swell_gdkComposeKeys(GdkEventKey *k) // return 0 if not in composition, 1 if mid-composition, >1 if composed
{
  const int state_max = 16;
  static guint16 state[state_max], state_pos;
  static GdkWindow *lw;
  if (k->window != lw)
  {
    state_pos=0;
    lw = k->window;
  }

  if (!IS_DEAD_KEY(k->keyval) && k->keyval != DEF_GKY(Multi_key) && !state_pos) return 0;

  static const guint16 mods[] = {
    DEF_GKY(Overlay1_Enable),
    DEF_GKY(Overlay2_Enable),
    DEF_GKY(Shift_L),
    DEF_GKY(Shift_R),
    DEF_GKY(Control_L),
    DEF_GKY(Control_R),
    DEF_GKY(Caps_Lock),
    DEF_GKY(Shift_Lock),
    DEF_GKY(Meta_L),
    DEF_GKY(Meta_R),
    DEF_GKY(Alt_L),
    DEF_GKY(Alt_R),
    DEF_GKY(Super_L),
    DEF_GKY(Super_R),
    DEF_GKY(Hyper_L),
    DEF_GKY(Hyper_R),
    DEF_GKY(Mode_switch),
    DEF_GKY(ISO_Level3_Shift),
    DEF_GKY(ISO_Level3_Latch),
    DEF_GKY(ISO_Level5_Shift),
    DEF_GKY(ISO_Level5_Latch),
  };

  if (!k->keyval) return 1;
  for (size_t x = 0; x < sizeof(mods)/sizeof(mods[0]);x++)
    if (mods[x] == k->keyval) return 1;

  if (k->type == GDK_KEY_PRESS)
  {
    if (k->keyval == DEF_GKY(BackSpace) || k->keyval == DEF_GKY(Escape))
      return 1;

    state[state_pos++] = k->keyval;
  }
  else
  {
    if (k->keyval == DEF_GKY(Escape))
      state_pos = 0;
    else if (k->keyval == DEF_GKY(BackSpace))
      state_pos--;
  }

  if (!state_pos) return 1;

  guint rv = find_compose_sequence_compact(state,state_pos);
  if (rv == 0) rv = find_compose_sequence_alg(state,state_pos);
  if (rv!=1 || WDL_NOT_NORMALLY(state_pos >= state_max)) state_pos = 0;
  return rv ? rv : 1;
}


static void OnKeyEvent(GdkEventKey *k)
{
  HWND hwnd = swell_oswindow_to_hwnd(k->window);
  if (!hwnd) return;
  HWND foc = GetFocusIncludeMenus();
  if (foc && IsChild(hwnd,foc)) hwnd=foc;
  else if (foc && foc->m_oswindow && !(foc->m_style&WS_CAPTION)) hwnd=foc; // for menus, event sent to other window due to gdk_window_set_override_redirect()

#ifdef SWELL_SUPPORT_GTK
  if (hwnd == swell_ime_get_target() &&
      swell_ime_context &&
      swell_gtk_im_context_filter_keypress &&
      swell_gtk_im_context_filter_keypress(swell_ime_context, k))
        return;
#endif

  int modifiers = 0;
  if (k->state&GDK_CONTROL_MASK) modifiers|=FCONTROL;
  if (k->state&GDK_MOD1_MASK) modifiers|=FALT;
  if (k->state&SWELL_WINDOWSKEY_GDK_MASK) modifiers|=FLWIN;
  if (k->state&GDK_SHIFT_MASK) modifiers|=FSHIFT;

  UINT msgtype = k->type == GDK_KEY_PRESS ? WM_KEYDOWN : WM_KEYUP;

  bool is_extended = false;
  guint kv;

  if ((kv = swell_gdkComposeKeys(k)))
  {
    if (kv==1) return;
    modifiers = 0;
  }
  else if ((kv = swell_gdkConvertKey(k->keyval, &is_extended)))
  {
    modifiers |= FVIRTKEY;

    if (modifiers & FSHIFT)
    {
      if (k->state&GDK_MOD2_MASK) // numlock on
      {
        // if shift+numpad home/end is sent while numlock is on, that means it should be treated
        // as unmodified home/end
        if (!is_extended && kv >= VK_PRIOR && kv <= VK_SELECT)
          modifiers &= ~FSHIFT;
      }
      else
      {
        // if numpadX is sent while numlock is off, then it should be treated as unmodified
        if (kv >= VK_NUMPAD0 && kv <= VK_NUMPAD9)
          modifiers &= ~FSHIFT;
      }
    }
  }
  else 
  {
    kv = k->keyval;
    if (kv >= 'a' && kv <= 'z')
    {
      kv += 'A'-'a';
      swell_is_likely_capslock = (modifiers&FSHIFT)!=0;
      modifiers |= FVIRTKEY;
    }
    else if (kv >= 'A' && kv <= 'Z')
    {
      swell_is_likely_capslock = (modifiers&FSHIFT)==0;
      modifiers |= FVIRTKEY;
    }
    else if (kv == ' ')
    {
      kv = VK_SPACE;
    }
    else if (kv >= '0' && kv <= '9')
    {
      modifiers |= FVIRTKEY;
    }
    else
    {
      if (kv >= DEF_GKY(Shift_L) ||
          (kv >= DEF_GKY(ISO_Lock) &&
           kv <= DEF_GKY(ISO_Last_Group_Lock))
         )
      {
        if (kv == DEF_GKY(Shift_L) || kv == DEF_GKY(Shift_R)) kv = VK_SHIFT;
        else if (kv == DEF_GKY(Control_L) || kv == DEF_GKY(Control_R)) kv = VK_CONTROL;
        else if (kv == DEF_GKY(Alt_L) || kv == DEF_GKY(Alt_R)) kv = VK_MENU;
        else if (kv == DEF_GKY(Super_L) || kv == DEF_GKY(Super_R)) kv = VK_LWIN;
        else return; // unknown modifie key

        msgtype = k->type == GDK_KEY_PRESS ? WM_SYSKEYDOWN : WM_SYSKEYUP;
        modifiers|=FVIRTKEY;
      }
      else if (kv > 255) 
      {
        guint v = gdk_keyval_to_unicode(kv);
        if (v) kv=v;
      }
      else
      {
        // treat as ASCII, clear shift flag (?)
        modifiers &= ~FSHIFT;
      }
    }
  }

  if (is_extended) modifiers |= 1<<24;

  MSG msg = { hwnd, msgtype, kv, modifiers, };
  INT_PTR extra_flags = 0;
  if (DialogBoxIsActive()) extra_flags |= 1;

  if (SWELLAppMain(SWELLAPP_PROCESSMESSAGE,(INT_PTR)&msg,extra_flags)<=0)
    SendMessage(hwnd, msg.message, kv, modifiers);
}

static HWND getMouseTarget(SWELL_OSWINDOW osw, POINT p, const HWND *hwnd_has_osw)
{
  HWND hwnd = GetCapture();
  if (hwnd) return hwnd;
  hwnd = hwnd_has_osw ? *hwnd_has_osw : swell_oswindow_to_hwnd(osw);
  if (!hwnd || swell_window_wants_all_input() == hwnd) return hwnd;
  return ChildWindowFromPoint(hwnd,p);
}

static void OnMotionEvent(GdkEventMotion *m)
{
  swell_lastMessagePos = MAKELONG(((int)m->x_root&0xffff),((int)m->y_root&0xffff));
  POINT p={(int)m->x, (int)m->y};
  HWND hwnd = getMouseTarget(m->window,p,NULL);

  if (hwnd)
  {
    POINT p2={(int)m->x_root, (int)m->y_root};
    hwnd->Retain();
    ScreenToClient(hwnd, &p2);
    SWELL_SendMouseMessage(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(p2.x, p2.y), (int)m->x_root, (int)m->y_root);
    if (hwnd) hwnd->Release();
  }
}

static void OnScrollEvent(GdkEventScroll *b)
{
  swell_lastMessagePos = MAKELONG(((int)b->x_root&0xffff),((int)b->y_root&0xffff));
  POINT p={(int)b->x, (int)b->y};

  HWND hwnd = getMouseTarget(b->window,p,NULL);
  if (hwnd)
  {
    POINT p2={(int)b->x_root, (int)b->y_root};
    // p2 is screen coordinates for WM_MOUSEWHEEL

#if SWELL_TARGET_GDK >= 3
    if (b->direction == GDK_SCROLL_SMOOTH)
    {
      const double dy = b->delta_y * 120.0, dx = b->delta_x * 120.0;
      const int vy = -(int)(dy >= 0 ? dy + 0.5 : dy - 0.5);
      const int vx = -(int)(dx >= 0 ? dx + 0.5 : dx - 0.5);
      if (hwnd) hwnd->Retain();
      if (vy) SWELL_SendMouseMessage(hwnd, WM_MOUSEWHEEL, (vy<<16), MAKELPARAM(p2.x, p2.y), (int)b->x_root, (int)b->y_root);
      if (vx) SWELL_SendMouseMessage(hwnd, WM_MOUSEHWHEEL, (vx<<16), MAKELPARAM(p2.x, p2.y), (int)b->x_root, (int)b->y_root);
      if (hwnd) hwnd->Release();
    }
    else
#endif
    {
      int msg=(b->direction == GDK_SCROLL_UP || b->direction == GDK_SCROLL_DOWN) ? WM_MOUSEWHEEL :
              (b->direction == GDK_SCROLL_LEFT || b->direction == GDK_SCROLL_RIGHT) ? WM_MOUSEHWHEEL : 0;

      if (msg)
      {
        int v = (b->direction == GDK_SCROLL_UP || b->direction == GDK_SCROLL_LEFT) ? 120 : -120;

        if (hwnd) hwnd->Retain();
        SWELL_SendMouseMessage(hwnd, msg, (v<<16), MAKELPARAM(p2.x, p2.y), (int)b->x_root, (int)b->y_root);
        if (hwnd) hwnd->Release();
      }
    }
  }
}

static DWORD s_last_focus_change_time;

static void OnButtonEvent(GdkEventButton *b)
{
  HWND hwnd = swell_oswindow_to_hwnd(b->window);
  if (!hwnd) return;
  hwnd->Retain();

  swell_lastMessagePos = MAKELONG(((int)b->x_root&0xffff),((int)b->y_root&0xffff));
  POINT p={(int)b->x, (int)b->y};
  HWND hwnd2 = getMouseTarget(b->window,p,&hwnd);
  if (hwnd2) hwnd2->Retain();

  POINT p2={(int)b->x_root, (int)b->y_root};
  ScreenToClient(hwnd2, &p2);

  int msg=WM_LBUTTONDOWN;
  if (b->button==2) msg=WM_MBUTTONDOWN;
  else if (b->button==3) msg=WM_RBUTTONDOWN;

  if (b->type == GDK_BUTTON_PRESS)
  {
    HWND oldFocus=GetFocus();
    if (!oldFocus || 
        oldFocus != hwnd2 ||
        (GetTickCount()-s_last_focus_change_time) < 500)
    {
      if (IsWindowEnabled(hwnd2))
        SendMessage(hwnd2,WM_MOUSEACTIVATE,0,0);
    }
  }

  if (hwnd && hwnd->m_oswindow && SWELL_focused_oswindow != hwnd->m_oswindow &&
      (b->type != GDK_BUTTON_RELEASE || PopupMenuIsActive()))
  {
    // 'b->type != GDK_BUTTON_RELEASE ||' might not be necessary, the only time this
    // appears to matter is when popup menus are active (focus events aren't sent
    // probably due to the override redirect menu windows)
    SWELL_focused_oswindow = hwnd->m_oswindow;
    update_menubar_activations();
  }


  // for doubleclicks, GDK actually seems to send:
  //   GDK_BUTTON_PRESS, GDK_BUTTON_RELEASE, 
  //   GDK_BUTTON_PRESS, GDK_2BUTTON_PRESS, GDK_BUTTON_RELEASE
  // win32 expects:
  //   WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDBLCLK, WM_LBUTTONUP
  // what we send:
  //   WM_LBUTTONDOWN, WM_LBUTTONUP, WM_LBUTTONDOWN, WM_LBUTTONUP, 
  //   WM_LBUTTONDBLCLK, WM_LBUTTONUP
  // there is an extra down/up pair, but it should behave fine with most code
  // (one hopes)

  if(b->type == GDK_BUTTON_RELEASE)
  {
   msg++; // convert WM_xBUTTONDOWN to WM_xBUTTONUP
  }
  else if(b->type == GDK_2BUTTON_PRESS) 
  {
    msg++; // convert WM_xBUTTONDOWN to WM_xBUTTONUP
    SWELL_SendMouseMessage(hwnd2, msg, 0, MAKELPARAM(p2.x, p2.y), (int)b->x_root, (int)b->y_root);

    // if capture was released by WM_LBUTTONUP, allow the DBLCLICK to go to the correct window
    HWND hwnd3 = !hwnd->m_hashaddestroy && hwnd->m_oswindow == b->window ?
        getMouseTarget(b->window,p,&hwnd) : NULL;
    if (hwnd3 != hwnd2)
    {
      if (hwnd2) hwnd2->Release();
      hwnd2 = hwnd3;
      if (hwnd2) hwnd2->Retain();
      p2.x = (int)b->x_root;
      p2.y = (int)b->y_root;
      ScreenToClient(hwnd2, &p2);
    }

    msg++; // convert WM_xBUTTONUP to WM_xBUTTONDBLCLK
  }

  SWELL_SendMouseMessage(hwnd2, msg, 0, MAKELPARAM(p2.x, p2.y), (int)b->x_root, (int)b->y_root);
  if (hwnd2) hwnd2->Release();
  hwnd->Release();
}


static HANDLE urilistToDropFiles(const POINT *pt, const guchar *gptr, gint sz)
{
  if (!gptr || sz <= 0) return NULL;
  gchar *text = g_strndup((const gchar*)gptr, sz);
  gchar **uris = g_uri_list_extract_uris(text);
  g_free(text);
  GString *files = g_string_new(NULL);
  for (gchar **uri = uris; *uri; ++uri)
  {
    gchar *hostname = NULL;
    gchar *path = g_filename_from_uri(*uri, &hostname, NULL);
    if (path && (!hostname || !g_ascii_strcasecmp(hostname, "localhost") ||
                 !g_ascii_strcasecmp(hostname, g_get_host_name())))
      g_string_append_len(files, path, strlen(path) + 1);
    g_free(path);
    g_free(hostname);
  }
  g_strfreev(uris);

  HANDLE gobj = NULL;
  if (files->len && files->len <= INT_MAX - sizeof(DROPFILES) - 1)
    gobj = GlobalAlloc(0, sizeof(DROPFILES) + files->len + 1);
  if (gobj)
  {
    DROPFILES *df = (DROPFILES*)gobj;
    memset(df, 0, sizeof(*df));
    df->pFiles = sizeof(DROPFILES);
    if (pt) df->pt = *pt;
    memcpy(df + 1, files->str, files->len + 1);
  }
  g_string_free(files, TRUE);
  return gobj;
}

static void OnSelectionNotifyEvent(GdkEventSelection *b)
{
  HWND hwnd = swell_oswindow_to_hwnd(b->window);
  if (!hwnd) return;

  if (hwnd == s_ddrop_hwnd && b->target == urilistatom())
  {
    POINT p = s_ddrop_pt;
    HWND cw=hwnd;
    RECT r;
    GetWindowContentViewRect(hwnd,&r);
    if (PtInRect(&r,p))
    {
      p.x -= r.left;
      p.y -= r.top;
      cw = ChildWindowFromPoint(hwnd,p);
    }
    if (!cw) cw=hwnd;

    guchar *gptr=NULL;
    GdkAtom fmt;
    gint unitsz=0;
    gint sz=gdk_selection_property_get(b->window,&gptr,&fmt,&unitsz);

    cleanup_dragctx(); // call gdk_drop_finish before sending WM_DROPFILES

    if (sz>0 && gptr)
    {
      POINT pt2 = s_ddrop_pt;
      ScreenToClient(cw,&pt2);
      HANDLE gobj = urilistToDropFiles(&pt2,gptr,sz);
      if (gobj)
      {
        SendMessage(cw,WM_DROPFILES,(WPARAM)gobj,0);
        GlobalFree(gobj);
      }
    }

    if (gptr) g_free(gptr);
    s_ddrop_hwnd=NULL;
    return;
  }

  s_ddrop_hwnd=NULL;

  GlobalFree(s_clipboard_getstate);
  s_clipboard_getstate=NULL;
  guchar *gptr=NULL;
  GdkAtom fmt;
  gint unitsz=0;
  gint sz=gdk_selection_property_get(b->window,&gptr,&fmt,&unitsz);
  if (sz>0 && gptr && (unitsz == 8 || unitsz == 16 || unitsz == 32))
  {
    WDL_FastString str;
    guchar *ptr = gptr;
    if (fmt == urilistatom())
    {
      s_clipboard_getstate = urilistToDropFiles(NULL,gptr,sz);
      if (s_clipboard_getstate)
        s_clipboard_getstate_fmt = fmt;
    }
    else
    {
      if (fmt == GDK_TARGET_STRING || fmt == utf8atom())
      {
        int lastc=0;
        while (sz >= unitsz/8)
        {
          sz -= unitsz/8;
          int c;
          if (unitsz==32) { c = *(unsigned int *)ptr; ptr+=4; }
          else if (unitsz==16)  { c = *(unsigned short *)ptr; ptr+=2; }
          else c = *ptr++;

          if (!c) break;

          if (c == '\n' && lastc != '\r') str.Append("\r",1);

          char bv[8];
          if (fmt != GDK_TARGET_STRING)
          {
            bv[0] = (char) ((unsigned char)c);
            str.Append(bv,1);
          }
          else
          {
            WDL_MakeUTFChar(bv,c,sizeof(bv));
            str.Append(bv);
          }

          lastc=c;
        }
        ptr = (guchar*)str.Get();
        sz=str.GetLength()+1;
      }

      s_clipboard_getstate = GlobalAlloc(0,sz);
      if (s_clipboard_getstate)
      {
        memcpy(s_clipboard_getstate,ptr,sz);
        s_clipboard_getstate_fmt = fmt;
      }
    }
  }
  if (gptr) g_free(gptr);
}

static bool is_our_oswindow(GdkWindow *w)
{
  while (w)
  {
    HWND hwnd = swell_oswindow_to_hwnd(w);
    if (hwnd) return true;
    w = gdk_window_get_effective_parent(w);
  }
  return false;

}

static void deactivateTimer(HWND hwnd, UINT uMsg, UINT_PTR tm, DWORD dwt)
{
  KillTimer(NULL,s_deactivate_timer);
  s_deactivate_timer=0;
  if (swell_app_is_inactive) return;
  GdkWindow *window = gdk_screen_get_active_window(gdk_screen_get_default());
  if (!is_our_oswindow(window))
    on_deactivate();
  if (window) g_object_unref(window);

  update_menubar_activations();
}

extern SWELL_OSWINDOW swell_ignore_focus_oswindow;
extern DWORD swell_ignore_focus_oswindow_until;

static bool OnDragEventDelegate(GdkEvent *event);


static void swell_gdkEventHandler(GdkEvent *evt, gpointer data)
{
  GdkEvent *oldEvt = s_cur_evt;
  s_cur_evt = evt;

  switch (evt->type)
  {
    case GDK_FOCUS_CHANGE:
        {
          bool do_menus = false;
          GdkEventFocus *fc = (GdkEventFocus *)evt;
          if (s_deactivate_timer) 
          {
            KillTimer(NULL,s_deactivate_timer);
            s_deactivate_timer=0;
            do_menus = true;
          }
          if (fc->in && is_our_oswindow(fc->window))
          {
            s_last_focus_change_time = GetTickCount();
            swell_on_toplevel_raise(fc->window);
            if (swell_ignore_focus_oswindow != fc->window || 
                (GetTickCount()-swell_ignore_focus_oswindow_until) < 0x10000000)
            {
              SWELL_focused_oswindow = fc->window;
              update_menubar_activations();
            }
            if (swell_app_is_inactive)
            {
              on_activate(0);
            }
          }
          else if (!swell_app_is_inactive)
          {
            s_deactivate_timer = SetTimer(NULL,0,200,deactivateTimer);
            if (gdk_options & OPTION_ALLOW_MAYBE_INACTIVE)
              do_menus = true;
          }
          if (do_menus)
            update_menubar_activations();
        }
    break;
    case GDK_SELECTION_REQUEST:
        OnSelectionRequestEvent((GdkEventSelection *)evt);
    break;

    case GDK_DELETE:
     {
       HWND hwnd = swell_oswindow_to_hwnd(((GdkEventAny*)evt)->window);
       if (hwnd)
       {
         hwnd->Retain();
         if (IsWindowEnabled(hwnd) &&
             !DestroyPopupMenus() && // ignore if a menu is open, instead just close the menu
             !SendMessage(hwnd,WM_CLOSE,0,0))
           SendMessage(hwnd,WM_COMMAND,IDCANCEL,0);
         hwnd->Release();
       }
     }
    break;
    case GDK_EXPOSE: // paint! GdkEventExpose...
      OnExposeEvent((GdkEventExpose *)evt);
    break;
    case GDK_CONFIGURE: // size/move, GdkEventConfigure
      OnConfigureEvent((GdkEventConfigure*)evt);
    break;
    case GDK_WINDOW_STATE: /// GdkEventWindowState for min/max
      OnWindowStateEvent((GdkEventWindowState*)evt);
    break;
    case GDK_GRAB_BROKEN:
      if (swell_oswindow_to_hwnd(((GdkEventAny*)evt)->window))
      {
        if (swell_captured_window)
        {
          SendMessage(swell_captured_window,WM_CAPTURECHANGED,0,0);
          swell_captured_window=0;
        }
      }
    break;
    case GDK_KEY_PRESS:
    case GDK_KEY_RELEASE:
      swell_dlg_destroyspare();
#ifdef SWELL_SUPPORT_GTK
      swell_im_update_candidates_location();
#endif
      OnKeyEvent((GdkEventKey *)evt);
    break;
#ifdef GDK_AVAILABLE_IN_3_4
    case GDK_TOUCH_BEGIN:
    case GDK_TOUCH_UPDATE:
    case GDK_TOUCH_END:
    case GDK_TOUCH_CANCEL:
      {
        GdkEventTouch *e = (GdkEventTouch *)evt;
        static guint32 touchptr_lasttime; 
        bool doubletap = false;
        if (evt->type == GDK_TOUCH_BEGIN && !g_swell_touchptr)
        {
          DWORD now = e->time;
          doubletap = touchptr_lasttime && 
                      now >= touchptr_lasttime && 
                      now < touchptr_lasttime+350;
          touchptr_lasttime = now;
          g_swell_touchptr = e->sequence;
          g_swell_touchptr_wnd = e->window;
        }

        if (!e->sequence || e->sequence != g_swell_touchptr) 
        {
          touchptr_lasttime=0;
          break;
        }

        if (e->type == GDK_TOUCH_UPDATE)
        {
          GdkEventMotion m;
          memset(&m,0,sizeof(m));
          m.type = GDK_MOTION_NOTIFY;
          m.window = e->window;
          m.time = e->time;
          m.x = e->x;
          m.y = e->y;
          m.axes = e->axes;
          m.state = e->state;
          m.device = e->device;
          m.x_root = e->x_root;
          m.y_root = e->y_root;
          OnMotionEvent(&m);
        }
        else
        {
          GdkEventButton but;
          memset(&but,0,sizeof(but));
          if (e->type == GDK_TOUCH_BEGIN) 
          {
            but.type = doubletap ? GDK_2BUTTON_PRESS:GDK_BUTTON_PRESS;
          }
          else 
          {
            but.type = GDK_BUTTON_RELEASE;
            g_swell_touchptr = NULL;
          }
          but.window = e->window;
          but.time = e->time;
          but.x = e->x;
          but.y = e->y;
          but.axes = e->axes;
          but.state = e->state;
          but.device = e->device;
          but.button = 1;
          but.x_root = e->x_root;
          but.y_root = e->y_root;
          swell_dlg_destroyspare();
          OnButtonEvent(&but);
        } 
      }
    break;
#endif
    case GDK_MOTION_NOTIFY:
      gdk_event_request_motions((GdkEventMotion *)evt);
      OnMotionEvent((GdkEventMotion *)evt);
    break;
    case GDK_SCROLL:
      OnScrollEvent((GdkEventScroll*)evt);
    break;
    case GDK_BUTTON_PRESS:
    case GDK_2BUTTON_PRESS:
    case GDK_BUTTON_RELEASE:
      swell_dlg_destroyspare();
      OnButtonEvent((GdkEventButton*)evt);
    break;
    case GDK_SELECTION_NOTIFY:
      OnSelectionNotifyEvent((GdkEventSelection *)evt);
    break;
    case GDK_DRAG_ENTER:
    case GDK_DRAG_MOTION:
    case GDK_DROP_START:
    case GDK_DROP_FINISHED:
    case GDK_DRAG_LEAVE:
      if (OnDragEventDelegate(evt))
        return;
    break;
    case GDK_DRAG_STATUS:
    break;

    default:
          //printf("msg: %d\n",evt->type);
    break;
  }
#if defined(SWELL_SUPPORT_GTK) || defined(SWELL_TARGET_WAYLAND)
  if (swell_gtk_main_do_event)
    swell_gtk_main_do_event(evt);
#endif
  s_cur_evt = oldEvt;
}

static void run_drag_finish_abort();
static bool validate_top_hwnd(HWND hwnd);

void swell_oswindow_begin_drag_gdk(HWND) { }
bool swell_oswindow_from_point_gdk(POINT, HWND *) { return false; }
bool swell_oswindow_can_reuse_gdk() { return true; }
void swell_oswindow_end_modal_gdk(HWND) { }

void SWELL_RunEvents_gdk()
{
  if (SWELL_gdk_active>0) 
  {
#if SWELL_TARGET_GDK == 2
    gdk_window_process_all_updates();
#endif

    GMainContext *ctx=g_main_context_default();
    while (g_main_context_iteration(ctx,FALSE)) {}

    if (s_ddrop_defer_finish && (GetTickCount() - s_ddrop_defer_finish_until)>500)
    {
#ifdef _DEBUG
      printf("swell-generic-gdk: cleaning up gdk drag context after timeout from stale drag\n");
#endif
      cleanup_dragctx();
    }

    DWORD dt;
    if (s_ddrop_forward_last_has_dropped &&
        s_ddrop_forward_last_source &&
        (dt = GetTickCount() - s_ddrop_forward_last_source_time) > 3000 && // after 3s, timeout
        dt < 10000 &&
        validate_top_hwnd(s_ddrop_forward_last_hwnd) &&
        s_ddrop_forward_last_hwnd->m_oswindow)
    {
#ifdef _DEBUG
      printf("swell-generic-gdk: sending XdndFinished after timeout from stale drag\n");
#endif
      run_drag_finish_abort();
      s_ddrop_forward_last_hwnd = NULL;
      s_ddrop_forward_last_container = s_ddrop_forward_last_source = 0;
      s_ddrop_forward_last_target = 0;
      s_ddrop_forward_last_has_dropped = false;
    }
  }
}

bool swell_oswindow_set_fullscreen_gdk(HWND hwnd, int fs) // fs=2 if window might have owned children
{
  if (!hwnd) return false;
  if (fs==2 && (gdk_options & OPTION_FULLSCREEN_FOR_OWNER_WINDOWS)!=OPTION_FULLSCREEN_FOR_OWNER_WINDOWS) return false;

  const int stylemask = WS_BORDER|WS_CAPTION|WS_THICKFRAME;
  if (!hwnd->m_oswindow || !(gdk_options & OPTION_FULLSCREEN_DYNAMIC))
  {
    hwnd->m_oswindow_fullscreen = fs ? WS_VISIBLE | (hwnd->m_style & stylemask) : 0;
    return true; // request caller hide/show
  }

  // OPTION_FULLSCREEN_DYNAMIC and window exists, modify state
  if (fs)
  {
    hwnd->m_oswindow_fullscreen = WS_VISIBLE | (hwnd->m_style & stylemask);
    hwnd->m_style &= ~stylemask;
    gdk_window_fullscreen((GdkWindow *)hwnd->m_oswindow);
  }
  else
  {
    hwnd->m_style |= (hwnd->m_oswindow_fullscreen & stylemask);
    hwnd->m_oswindow_fullscreen = 0;
    gdk_window_unfullscreen((GdkWindow *)hwnd->m_oswindow);
  }
  return false;
}

void swell_oswindow_update_exstyle_gdk(HWND hwnd)
{
  GdkWindow *window = (GdkWindow *)hwnd->m_oswindow;
  if (window)
  {
    const int mask = WS_EX_LAYERED | WS_EX_TRANSPARENT;
#if SWELL_TARGET_GDK == 2
    GdkRegion *region = (hwnd->m_exstyle & mask) == mask ? gdk_region_new() : NULL;
    gdk_window_input_shape_combine_region(window,region,0,0);
    if (region) gdk_region_destroy(region);
#else
    cairo_region_t *region = (hwnd->m_exstyle & mask) == mask ? cairo_region_create() : NULL;
    gdk_window_input_shape_combine_region(window,region,0,0);
    if (region) cairo_region_destroy(region);
#endif
  }
}

void swell_oswindow_update_style_gdk(HWND hwnd, LONG oldstyle)
{
  const LONG val = hwnd->m_style, ret = oldstyle;
  if (hwnd->m_oswindow && ((ret^val)& WS_CAPTION))
  {
    swell_hide_owned_windows_transient(hwnd);

    gdk_window_hide((GdkWindow *)hwnd->m_oswindow);
    if (val & WS_CAPTION)
    {
      if (val & WS_THICKFRAME)
        gdk_window_set_decorations((GdkWindow *)hwnd->m_oswindow,(GdkWMDecoration) (GDK_DECOR_ALL | GDK_DECOR_MENU));
      else
        gdk_window_set_decorations((GdkWindow *)hwnd->m_oswindow,(GdkWMDecoration) (GDK_DECOR_BORDER|GDK_DECOR_TITLE|GDK_DECOR_MINIMIZE));
    }
    else
    {
      gdk_window_set_decorations((GdkWindow *)hwnd->m_oswindow,(GdkWMDecoration) 0);
    }
    hwnd->m_oswindow_private |= PRIVATE_NEEDSHOW;
  }
}

void swell_oswindow_update_enable_gdk(HWND hwnd)
{
  if (hwnd->m_oswindow && !swell_app_is_inactive)
    gdk_window_set_accept_focus((GdkWindow *)hwnd->m_oswindow,hwnd->m_enabled);
}

int SWELL_SetWindowLevel_gdk(HWND hwnd, int newlevel)
{
  int rv=0;
  if (hwnd)
  {
    rv = hwnd->m_israised ? 1 : 0;
    hwnd->m_israised = newlevel>0;
    if (hwnd->m_oswindow) gdk_window_set_keep_above((GdkWindow *)hwnd->m_oswindow,newlevel>0 && !swell_app_is_inactive);
  }
  return rv;
}

void SWELL_GetViewPort_gdk(RECT *r, const RECT *sourcerect, bool wantWork)
{
  r->left=r->top=0;
  r->right=1024;
  r->bottom=768;
  GdkScreen *defscr = gdk_screen_get_default();
  if (!defscr) return;
  const gint n = gdk_screen_get_n_monitors(defscr);
  if (n < 1) return;

  const gint prim = gdk_screen_get_primary_monitor(defscr);
  double best_score = -1e20;
  RECT sr;
  if (sourcerect) sr = *sourcerect;

  for (gint idx = 0; idx < n; idx ++)
  {
    GdkRectangle rc={0,0,1024,1024};
    if (!sourcerect && prim>0) idx = prim;

#if SWELL_TARGET_GDK != 2
    if (wantWork)
      gdk_screen_get_monitor_workarea(defscr,idx,&rc);
    else
#endif
      gdk_screen_get_monitor_geometry(defscr,idx,&rc);

    RECT tmp;
    tmp.left=rc.x;
    tmp.top = rc.y;
    tmp.right=rc.x+rc.width;
    tmp.bottom=rc.y+rc.height;
    if (!sourcerect || n < 2)
    {
      *r = tmp;
      break;
    }

    double score;
    RECT res;
    if (IntersectRect(&res, &tmp, &sr))
    {
      score = wdl_abs((res.right-res.left) * (res.bottom-res.top));
    }
    else
    {
      int dx = 0, dy = 0;
      if (tmp.left > sr.right) dx = tmp.left - sr.right;
      else if (tmp.right < sr.left) dx = sr.left - tmp.right;
      if (tmp.bottom < sr.top) dy = tmp.bottom - sr.top;
      else if (tmp.top > sr.bottom) dy = tmp.top - sr.bottom;
      score = - (dx*dx + dy*dy);
    }

    if (!idx || score > best_score)
    {
      best_score = score;
      *r = tmp;
    }
  }
}


bool GetWindowRect_gdk(HWND hwnd, RECT *r)
{
  if (!hwnd) return false;
  if (hwnd->m_oswindow)
  {
#ifdef SWELL_GDK_IMPROVE_WINDOWRECT
    GdkRectangle gr;
    gdk_window_get_frame_extents((GdkWindow *)hwnd->m_oswindow,&gr);

    r->left=gr.x;
    r->top=gr.y;
    r->right=gr.x + gr.width;
    r->bottom = gr.y + gr.height;
#else
    // this is wrong (returns client rect in screen coordinates), but gdk_window_get_frame_extents() doesn't seem to work 
    gint x=hwnd->m_position.left,y=hwnd->m_position.top;
    gdk_window_get_root_origin((GdkWindow *)hwnd->m_oswindow,&x,&y);
    r->left=x;
    r->top=y;
    r->right=x + hwnd->m_position.right - hwnd->m_position.left;
    r->bottom = y + hwnd->m_position.bottom - hwnd->m_position.top;
#endif

    return true;
  }

  r->left=r->top=0; 
  hwnd->Retain();
  ClientToScreen(hwnd,(LPPOINT)r);
  r->right = r->left + hwnd->m_position.right - hwnd->m_position.left;
  r->bottom = r->top + hwnd->m_position.bottom - hwnd->m_position.top;
  const bool destroyed = hwnd->m_hashaddestroy != 0;
  hwnd->Release();
  return !destroyed;
}

void swell_oswindow_begin_resize_gdk(SWELL_OSWINDOW wnd)
{
  // make sure window is resizable (hints will be re-set on upcoming CONFIGURE event)
  gdk_window_set_geometry_hints((GdkWindow *)wnd,NULL,(GdkWindowHints) 0);
}

void swell_oswindow_resize_gdk(SWELL_OSWINDOW wnd, int reposflag, RECT f)
{
#ifdef SWELL_GDK_IMPROVE_WINDOWRECT
  if (reposflag & 2)
  {
    // increase size to include titlebars etc
    GdkRectangle gr;
    gdk_window_get_frame_extents((GdkWindow *)wnd,&gr);
    gint cw=gr.width, ch=gr.height;
    gdk_window_get_geometry((GdkWindow *)wnd,NULL,NULL,&cw,&ch);
    // when it matters, this seems to always make gr.height=ch, which is pointless
    f.right -= gr.width - cw;
    f.bottom -= gr.height - ch;
  }
#endif
  if ((reposflag&3)==3) gdk_window_move_resize((GdkWindow *)wnd,f.left,f.top,f.right-f.left,f.bottom-f.top);
  else if (reposflag&2) gdk_window_resize((GdkWindow *)wnd,f.right-f.left,f.bottom-f.top);
  else if (reposflag&1) gdk_window_move((GdkWindow *)wnd,f.left,f.top);
}

void swell_oswindow_postresize_gdk(HWND hwnd, RECT f)
{ 
  if (hwnd->m_oswindow && (hwnd->m_oswindow_private&PRIVATE_NEEDSHOW) && !hwnd->m_oswindow_fullscreen)
  {
    gdk_window_show((GdkWindow *)hwnd->m_oswindow);
    if (hwnd->m_style & WS_CAPTION) gdk_window_unmaximize((GdkWindow *)hwnd->m_oswindow); // fixes Kwin
    swell_oswindow_resize_gdk(hwnd->m_oswindow,3,f); // fixes xfce
    hwnd->m_oswindow_private &= ~PRIVATE_NEEDSHOW;

    swell_set_owned_windows_transient(hwnd,false);
  }
  if (hwnd->m_oswindow && !(hwnd->m_style&WS_THICKFRAME))
  {
    // kwin requires this for non-sizeable windows (doing it in the configure event is too late, apparently)
    GdkGeometry h;
    memset(&h,0,sizeof(h));
    h.max_width = h.min_width = f.right - f.left;
    h.max_height = h.min_height = f.bottom - f.top;
    gdk_window_set_geometry_hints((GdkWindow *)hwnd->m_oswindow,&h,(GdkWindowHints) ((hwnd->m_has_had_position ? GDK_HINT_POS : 0) | GDK_HINT_MIN_SIZE | GDK_HINT_MAX_SIZE));
  }
}

void UpdateWindow_gdk(HWND hwnd)
{
#if SWELL_TARGET_GDK == 2
  if (hwnd)
  {
    while (hwnd && !hwnd->m_oswindow) hwnd=hwnd->m_parent;
    if (hwnd && hwnd->m_oswindow) gdk_window_process_updates((GdkWindow *)hwnd->m_oswindow,true);
  }
#endif
}

void swell_oswindow_invalidate_gdk(HWND hwnd, const RECT *r)
{ 
  GdkRectangle gdkr;
  if (r)
  {
    gdkr.x = r->left;
    gdkr.y = r->top;
    gdkr.width = r->right-r->left;
    gdkr.height = r->bottom-r->top;
  }

  gdk_window_invalidate_rect((GdkWindow *)hwnd->m_oswindow,r ? &gdkr : NULL,true);
}



bool OpenClipboard_gdk(HWND hwndDlg)
{
  RegisterClipboardFormat_gdk(NULL);
  s_clip_hwnd=hwndDlg ? hwndDlg : SWELL_topwindows; 
  s_clipboard_written = false;

  GlobalFree(s_clipboard_getstate);
  s_clipboard_getstate = NULL;
  s_clipboard_getstate_fmt = NULL;

  s_clipboard_enumstate.DeleteAll();

  return true; 
}

static HANDLE req_clipboard(GdkAtom type)
{
  if (s_clipboard_getstate_fmt == type) return s_clipboard_getstate;
  if (type == tgtatom() && s_clipboard_getstate_fmt == atomatom())
    return s_clipboard_getstate;

  HWND h = s_clip_hwnd;
  while (h && !h->m_oswindow) h = h->m_parent;

  if (h && SWELL_gdk_active > 0)
  {
    GlobalFree(s_clipboard_getstate);
    s_clipboard_getstate=NULL;

    GdkDisplay *disp = gdk_window_get_display((GdkWindow *)h->m_oswindow);
    if (WDL_NORMALLY(disp))
    {
      xcb_connection_t *connection = XGetXCBConnection(gdk_x11_display_get_xdisplay(disp));
      xcb_get_selection_owner_reply_t *reply = xcb_get_selection_owner_reply(connection,
          xcb_get_selection_owner(connection, gdk_x11_atom_to_xatom_for_display(disp, GDK_SELECTION_CLIPBOARD)), NULL);
      const bool owned = reply && reply->owner != XCB_NONE;
      free(reply);
      if (!owned) return NULL;
    }

    gdk_selection_convert((GdkWindow *)h->m_oswindow,GDK_SELECTION_CLIPBOARD,type,GDK_CURRENT_TIME);
 
    GMainContext *ctx=g_main_context_default();
    DWORD startt = GetTickCount();
    for (;;)
    {
      while (!s_clipboard_getstate && GetTickCount()-startt < 500 && g_main_context_iteration(ctx,FALSE)) {}

      if (s_clipboard_getstate) 
      {
        if (s_clipboard_getstate_fmt == type) return s_clipboard_getstate;
        if (type == tgtatom() && s_clipboard_getstate_fmt == atomatom())
          return s_clipboard_getstate;
        return NULL;
      }

      if ((GetTickCount()-startt) > 500) break;
      Sleep(10);
    }
  }
  return NULL;
}

void CloseClipboard_gdk()
{ 
  s_clipboard_written = false;
  s_clipboard_enumstate.DeleteAll();
  s_clip_hwnd=NULL; 
}

UINT EnumClipboardFormats_gdk(UINT lastfmt)
{
  if (lastfmt == 0 && !s_clipboard_enumstate.GetSize())
  {
    HANDLE h = req_clipboard(tgtatom());
    if (!h) return 0;
    int sz = GlobalSize(h) / (int)sizeof(GdkAtom);
    const char *l = (const char *)h;
    for (int x = 0; x < sz; x ++)
    {
      GdkAtom a;
      memcpy(&a,l + x*sizeof(GdkAtom), sizeof(a));
      UINT c = clipboard_type_from_atom(a);
      if (c) s_clipboard_enumstate.Insert(c);
    }
  }

  int x = 0;
  UINT fmt;
  if (lastfmt) while (s_clipboard_enumstate.Enumerate(x++,&fmt) && fmt != lastfmt);
  return s_clipboard_enumstate.Enumerate(x,&fmt) ? fmt : 0;
}

HANDLE GetClipboardData_gdk(UINT type)
{
  RegisterClipboardFormat_gdk(NULL);

  GdkAtom a;
  if (atom_from_clipboard_type(type,&a))
  {
    return req_clipboard(a);
  }

  return NULL;
}


void EmptyClipboard_gdk()
{
  for (int x = 0; x < s_clipboard_setstate_data.GetSize(); x ++)
    GlobalFree(s_clipboard_setstate_data.Get()[x]);
  s_clipboard_setstate.Resize(0);
  s_clipboard_setstate_data.Resize(0);
}

void SetClipboardData_gdk(UINT type, HANDLE h)
{
  RegisterClipboardFormat_gdk(NULL);
  GdkAtom a;
  if (atom_from_clipboard_type(type,&a))
  {
    HANDLE *state = find_clipboard_setstate(a);
    if (!state)
    {
      s_clipboard_setstate.Add(a);
      s_clipboard_setstate_data.Add(h);
    }
    else if (*state != h)
    {
      GlobalFree(*state);
      *state = h;
    }

    if (!s_clipboard_window)
    {
      GdkWindowAttr attr={0,};
      attr.title = (char *)"swell clipboard";
      attr.event_mask = GDK_ALL_EVENTS_MASK;
      attr.wclass = GDK_INPUT_ONLY;
      attr.window_type = GDK_WINDOW_TOPLEVEL;
      s_clipboard_window = gdk_window_new(NULL,&attr,0);
    }
    if (s_clipboard_window && !s_clipboard_written)
    {
      s_clipboard_written = true;
      s_clipboard_enumstate.DeleteAll();
      gdk_selection_owner_set(s_clipboard_window,GDK_SELECTION_CLIPBOARD,GDK_CURRENT_TIME,TRUE);
    }
    if (WDL_NORMALLY(type != 0))
      s_clipboard_enumstate.Insert(type);
  }
}

UINT RegisterClipboardFormat_gdk(const char *desc)
{
  if (!s_clip_fmts.GetSize())
  {
    clip_fmt c[2] = {
      { "SWELL__CF_TEXT", utf8atom() },
      { "SWELL__CF_HDROP", urilistatom() },
    };
    s_clip_fmts.Add(c,sizeof(c)/sizeof(c[0]));
  }

  if (!desc || !*desc) return 0;

  for (int x = 0; x < s_clip_fmts.GetSize(); x++)
    if (!strcmp(s_clip_fmts.Get()[x].str,desc)) return x + 1;

  char tmp[512];
  snprintf(tmp,sizeof(tmp),"application/swell-%s",desc);

  clip_fmt c1 = { strdup(desc), gdk_atom_intern(tmp, 0) };
  s_clip_fmts.Add(c1);

  return s_clip_fmts.GetSize();
}


void GetCursorPos_gdk(POINT *pt)
{
  pt->x=0;
  pt->y=0;
  if (SWELL_gdk_active>0)
  {
//#if SWELL_TARGET_GDK == 3
//    GdkDevice *dev=NULL;
//    if (s_cur_evt) dev = gdk_event_get_device(s_cur_evt);
//    if (!dev) dev = gdk_device_manager_get_client_pointer(gdk_display_get_device_manager(gdk_display_get_default()));
//    if (dev) gdk_device_get_position(dev,NULL,&pt->x,&pt->y);
//#else
    gdk_display_get_pointer(gdk_display_get_default(),NULL,&pt->x,&pt->y,NULL);
//#endif
  }
}


WORD GetAsyncKeyState_gdk(int key)
{
  if (SWELL_gdk_active>0)
  {
    GdkModifierType mod=(GdkModifierType)0;
    HWND h = GetFocus();
    while (h && !h->m_oswindow) h = h->m_parent;
//#if SWELL_TARGET_GDK == 3
//    GdkDevice *dev=NULL;
//    if (s_cur_evt) dev = gdk_event_get_device(s_cur_evt);
//    if (!dev) dev = gdk_device_manager_get_client_pointer(gdk_display_get_device_manager(gdk_display_get_default()));
//    if (dev) gdk_window_get_device_position(h?  h->m_oswindow : gdk_get_default_root_window(),dev, NULL, NULL,&mod);
//#else
    gdk_window_get_pointer(h?  (GdkWindow *)h->m_oswindow : gdk_get_default_root_window(),NULL,NULL,&mod);
//#endif
 
    if (key == VK_LBUTTON) return ((mod&GDK_BUTTON1_MASK)||g_swell_touchptr)?0x8000:0;
    if (key == VK_MBUTTON) return (mod&GDK_BUTTON2_MASK)?0x8000:0;
    if (key == VK_RBUTTON) return (mod&GDK_BUTTON3_MASK)?0x8000:0;

    if (key == VK_CONTROL) return (mod&GDK_CONTROL_MASK)?0x8000:0;
    if (key == VK_MENU) return (mod&GDK_MOD1_MASK)?0x8000:0;
    if (key == VK_SHIFT) return (mod&GDK_SHIFT_MASK)?0x8000:0;
    if (key == VK_LWIN) return (mod&SWELL_WINDOWSKEY_GDK_MASK)?0x8000:0;
  }
  return 0;
}

DWORD GetMessagePos_gdk()
{  
  return swell_lastMessagePos;
}

struct bridgeState {
  bridgeState(bool needrep, GdkWindow *_w, Window _nw, Display *_disp, GdkWindow *_curpar, HWND _hwnd_child);
  ~bridgeState();

  GdkWindow *w;
  Window native_w;
  Display *native_disp;
  xcb_connection_t *connection;
  GdkWindow *cur_parent;
  Window cur_parent_xid;
  Window cur_parent_xid2; // first child in xid, if any, otherwise cur_parent_xid
  HWND hwnd_child;

  bool lastvis;
  bool need_reparent;
  RECT lastrect;

  GLXContext gl_ctx;
};

static bridgeState *s_last_gl_ctx;

static WDL_PtrList<bridgeState> filter_windows;
bridgeState::~bridgeState()
{
  if (gl_ctx)
  {
    if (s_last_gl_ctx == this)
    {
      glXMakeCurrent(native_disp,None, NULL);
      s_last_gl_ctx = NULL;
    }

    glXDestroyContext(native_disp,gl_ctx);
    gl_ctx = NULL;
  }
  if (native_w && s_ddrop_forward_last_container == native_w)
    s_ddrop_forward_last_container = 0;
  filter_windows.DeletePtr(this);
  if (w)
  {
    if (!need_reparent)
    {
      // if this window is a child of another window, it will get destroyed by the hierarchy unless it is fully
      // released (we could do g_object_unref() again here, but reparenting feels safer in this context)
      gdk_window_reparent(w,NULL,0,0);
    }
    g_object_unref(G_OBJECT(w));
    xcb_discard_reply(connection, xcb_destroy_window_checked(connection, native_w).sequence);
  }
}

static xcb_window_t get_x11_first_child(xcb_connection_t *connection, xcb_window_t xid)
{
  if (!connection || !xid) return xid;
  xcb_query_tree_reply_t *tree = xcb_query_tree_reply(connection, xcb_query_tree(connection, xid), NULL);
  xcb_window_t child = tree && xcb_query_tree_children_length(tree) ? xcb_query_tree_children(tree)[0] : xid;
  free(tree);
  return child;
}

bridgeState::bridgeState(bool needrep, GdkWindow *_w, Window _nw, Display *_disp, GdkWindow *_curpar, HWND _hwnd_child)
{
  hwnd_child = _hwnd_child;
  gl_ctx = NULL;
  w=_w;
  native_w=_nw;
  native_disp=_disp;
  connection=XGetXCBConnection(_disp);
  lastvis=false;
  need_reparent=needrep;
  cur_parent = _curpar;
  cur_parent_xid = _curpar ? GDK_WINDOW_XID(_curpar) : 0;
  cur_parent_xid2 = get_x11_first_child(connection, cur_parent_xid);
  memset(&lastrect,0,sizeof(lastrect));
  filter_windows.Add(this);
}

static LRESULT xbridgeProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
  switch (uMsg)
  {
    case WM_DESTROY:
      if (hwnd && hwnd->m_private_data)
      {
        bridgeState *bs = (bridgeState*)hwnd->m_private_data;
        hwnd->m_private_data = 0;
        delete bs;
      }
    break;
    case WM_TIMER:

      if (wParam == 1010)
      {
        // callers can SetTimer(hwnd_container,1010,X,NULL) and have the child X window resized to fit the parent
        // they are only resized once, but it is deferred by timer until the window is actually there.
        // (if the window was created by another connection to the X server than ours, the window might not yet
        // be valid on the X server).
        bridgeState *bs = (bridgeState*)hwnd->m_private_data;

        RECT r;
        GetClientRect(hwnd,&r);
        if (r.right>0 && r.bottom>0 && bs)
        {
          // if a plug-in created a window on a separate X11 connection, it might not be valid yet.
          xcb_window_t child = get_x11_first_child(bs->connection, bs->native_w);
          if (child == bs->native_w) return 0;
          xcb_size_hints_t hints = {};
          if (xcb_icccm_get_wm_normal_hints_reply(bs->connection,
              xcb_icccm_get_wm_normal_hints(bs->connection, child), &hints, NULL))
          {
            if (hints.flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE)
            {
              r.right = wdl_max(r.right, hints.min_width);
              r.bottom = wdl_max(r.bottom, hints.min_height);
            }
            if (hints.flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE)
            {
              if (hints.max_width > 0) r.right = wdl_min(r.right, hints.max_width);
              if (hints.max_height > 0) r.bottom = wdl_min(r.bottom, hints.max_height);
            }
          }
          const uint32_t size[] = { (uint32_t)r.right, (uint32_t)r.bottom };
          xcb_discard_reply(bs->connection, xcb_configure_window_checked(bs->connection, child,
              XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size).sequence);
          xcb_flush(bs->connection);
        }
        KillTimer(hwnd,wParam);
      }

      if (wParam != 1) break;
    case WM_MOVE:
    case WM_SIZE:
      if (hwnd && hwnd->m_private_data)
      {
        bridgeState *bs = (bridgeState*)hwnd->m_private_data;
        if (bs->w)
        {
          HWND h = hwnd->m_parent;
          RECT tr = hwnd->m_position;
          while (h)
          {
            RECT cr = h->m_position;
            if (h->m_oswindow)
            {
              cr.right -= cr.left;
              cr.bottom -= cr.top;
              cr.left=cr.top=0;
            }

            if (h->m_wndproc)
            {
              NCCALCSIZE_PARAMS p = {{ cr }};
              h->m_wndproc(h,WM_NCCALCSIZE,0,(LPARAM)&p);
              cr = p.rgrc[0];
            }
            tr.left += cr.left;
            tr.top += cr.top;
            tr.right += cr.left;
            tr.bottom += cr.top;

            if (tr.left < cr.left) tr.left=cr.left;
            if (tr.top < cr.top) tr.top = cr.top;
            if (tr.right > cr.right) tr.right = cr.right;
            if (tr.bottom > cr.bottom) tr.bottom = cr.bottom;

            if (h->m_oswindow) break;
            h=h->m_parent;
          }

          // todo: need to periodically check to see if the plug-in has resized its window
          bool vis = IsWindowVisible(hwnd);
          if (vis)
          {
#if SWELL_TARGET_GDK == 2
            gint w=0,hh=0,d=0;
            gdk_window_get_geometry(bs->w,NULL,NULL,&w,&hh,&d);
#else
            gint w=0,hh=0;
            gdk_window_get_geometry(bs->w,NULL,NULL,&w,&hh);
#endif
            if (w > bs->lastrect.right-bs->lastrect.left)
            {
              bs->lastrect.right = bs->lastrect.left + w;
              tr.right++; // workaround "bug" in GDK -- if bs->w was resized via Xlib, GDK won't resize it unless it thinks the size changed
            }
            if (hh > bs->lastrect.bottom-bs->lastrect.top)
            {
              bs->lastrect.bottom = bs->lastrect.top + hh;
              tr.bottom++; // workaround "bug" in GDK -- if bs->w was resized via Xlib, GDK won't resize it unless it thinks the size changed
            }
          }

          if (h && h->m_oswindow != bs->cur_parent)
            bs->need_reparent = true;

          if (h && (bs->need_reparent || (vis != bs->lastvis) || (vis&&memcmp(&tr,&bs->lastrect,sizeof(RECT)))))
          {
            if (bs->lastvis && !vis)
            {
              gdk_window_hide(bs->w);
              bs->lastvis = false;
            }

            if (bs->need_reparent)
            {
              gdk_window_reparent(bs->w,(GdkWindow *)h->m_oswindow,tr.left,tr.top);
              gdk_window_resize(bs->w, tr.right-tr.left,tr.bottom-tr.top);
              bs->lastrect=tr;

              bs->cur_parent = (GdkWindow *)h->m_oswindow;
              bs->cur_parent_xid = h->m_oswindow ? GDK_WINDOW_XID((GdkWindow *)h->m_oswindow) : 0;
              bs->cur_parent_xid2 = get_x11_first_child(bs->connection, bs->cur_parent_xid);
              bs->need_reparent=false;
              if (vis && bs->lastvis) gdk_window_show(bs->w);
            }
            else if (memcmp(&tr,&bs->lastrect,sizeof(RECT)))
            {
              bs->lastrect = tr;
              gdk_window_move_resize(bs->w,tr.left,tr.top, tr.right-tr.left, tr.bottom-tr.top);
            }
            if (vis && !bs->lastvis)
            {
              gdk_window_show(bs->w);
              gdk_window_raise(bs->w);
              bs->lastvis = true;
            }
          }
        }
      }
    break;
    case WM_USER+1000: // allow parent to query size of child window
      if (hwnd && hwnd->m_private_data && wParam && lParam)
      {
        bridgeState *bs = (bridgeState*)hwnd->m_private_data;
        if (bs->native_disp && bs->native_w)
        {
          // if a plug-in created a window on a separate X11 connection, it might not be valid yet.
          xcb_window_t child = get_x11_first_child(bs->connection, bs->native_w);
          if (child == bs->native_w) return 0;
          xcb_get_geometry_reply_t *geometry = xcb_get_geometry_reply(bs->connection,
              xcb_get_geometry(bs->connection, child), NULL);
          if (geometry)
          {
            *((int *)(INT_PTR)wParam) = geometry->width;
            *((int *)(INT_PTR)lParam) = geometry->height;
            free(geometry);
          }
        }
      }
    break;
  }
  return DefWindowProc(hwnd,uMsg,wParam,lParam);
}


static void forward_x11_drag_message(int gdkmsg, GdkEventDND *gdkevent, Window new_target, Window container)
{
  GdkDisplay *display = gdk_window_get_display(gdkevent->window);
  xcb_connection_t *connection = XGetXCBConnection(gdk_x11_display_get_xdisplay(display));
  if (WDL_NOT_NORMALLY(!connection)) return;

  if (WDL_NOT_NORMALLY(!container)) return;

  xcb_client_message_event_t xev = {};
  xev.response_type = XCB_CLIENT_MESSAGE;
  xev.window = new_target;
  xev.format = 32;
  xev.data.data32[0] = container;

  switch (gdkmsg)
  {
    case GDK_DRAG_ENTER:
      {
        // make sure our containerwindow is tagged XdndAware, in case the plug-in checks
        const uint32_t ver = 5;
        xcb_change_property(connection, XCB_PROP_MODE_REPLACE, container,
            gdk_x11_get_xatom_by_name_for_display(display, "XdndAware"), XCB_ATOM_ATOM, 32, 1, &ver);
      }

      xev.type = gdk_x11_get_xatom_by_name_for_display(display, "XdndEnter");
      xev.data.data32[1] = (3 << 24); // protocol version 3
      {
        // mime types in 2/3/4, prioritizing any uri-list
        WDL_TypedBuf<xcb_atom_t> types;
        GList *targets = gdk_drag_context_list_targets(gdkevent->context);
        for (int pass = 0; pass < 2; ++pass)
          for (GList *l = targets; l; l = l->next)
          {
            gchar *name = gdk_atom_name((GdkAtom)l->data);
            if (name && (!strstr(name, "uri-list")) == pass)
              types.Add(gdk_x11_atom_to_xatom_for_display(display, (GdkAtom)l->data));
            g_free(name);
          }
        for (int i = 0; i < types.GetSize() && i < 3; ++i) xev.data.data32[2+i] = types.Get()[i];
        if (types.GetSize() > 3)
        {
          xev.data.data32[1] |= 1;
          xcb_change_property(connection, XCB_PROP_MODE_REPLACE, container,
              gdk_x11_get_xatom_by_name_for_display(display, "XdndTypeList"),
              XCB_ATOM_ATOM, 32, types.GetSize(), types.Get());
        }
      }
    break;
    case GDK_DRAG_LEAVE:
      xev.type = gdk_x11_get_xatom_by_name_for_display(display, "XdndLeave");
    break;
    case GDK_DRAG_MOTION:
      xev.type = gdk_x11_get_xatom_by_name_for_display(display, "XdndPosition");
      xev.data.data32[1] = 0;
      xev.data.data32[2] = ((int)gdkevent->x_root << 16) | ((int)gdkevent->y_root & 0xFFFF);
      xev.data.data32[3] = gdkevent->time;
      switch (gdk_drag_context_get_suggested_action(gdkevent->context))
      {
        case GDK_ACTION_MOVE: xev.data.data32[4] = gdk_x11_get_xatom_by_name_for_display(display, "XdndActionMove"); break;
        case GDK_ACTION_LINK: xev.data.data32[4] = gdk_x11_get_xatom_by_name_for_display(display, "XdndActionLink"); break;
        case GDK_ACTION_PRIVATE: xev.data.data32[4] = gdk_x11_get_xatom_by_name_for_display(display, "XdndActionPrivate"); break;
        case GDK_ACTION_ASK: xev.data.data32[4] = gdk_x11_get_xatom_by_name_for_display(display, "XdndActionAsk"); break;
        default: xev.data.data32[4] = gdk_x11_get_xatom_by_name_for_display(display, "XdndActionCopy"); break;
      }
    break;
    case GDK_DROP_START:
      xev.type = gdk_x11_get_xatom_by_name_for_display(display, "XdndDrop");
      xev.data.data32[2] = gdkevent->time;
    break;
    default:
      WDL_ASSERT(false);
    return;
  }

  xcb_discard_reply(connection, xcb_send_event_checked(connection, false, new_target, 0, (const char*)&xev).sequence);
  xcb_flush(connection);
}


static void notify_drag_enter(int xpos, int ypos)
{
  if (!SWELL_DDrop_onDragEnter) return;

  const char *fn = swell_dragsrc_fn ? swell_dragsrc_fn : "/tmp/<<<<<unknown>>>>>>>";
  HGLOBAL h=GlobalAlloc(0,sizeof(DROPFILES) + strlen(fn) + 2);
  if (WDL_NORMALLY(h))
  {
    DROPFILES *hdr = (DROPFILES *)GlobalLock(h);
    if (WDL_NORMALLY(hdr))
    {
      memset(hdr,0,sizeof(*hdr));
      hdr->pFiles = sizeof(DROPFILES);
      hdr->pt.x = xpos;
      hdr->pt.y = ypos;
      char *ep = ((char *)hdr) + sizeof(*hdr);
      memcpy(ep, fn, strlen(fn)+1);
      ep[strlen(fn)+1] = 0;
      GlobalUnlock(h);
    }
    POINT pt = {xpos, ypos};
    SWELL_DDrop_onDragEnter(h,pt);
    GlobalFree(h);
  }
}

static bool validate_top_hwnd(HWND hwnd)
{
  if (!hwnd) return false;
  HWND h = SWELL_topwindows;
  while (h && h != hwnd) h = h->m_next;
  return h != NULL;
}

static bool validate_bridged_xw_from_tlhwnd(HWND hwnd, Window xw)
{
  if (WDL_NOT_NORMALLY(!hwnd || !hwnd->m_oswindow || !xw)) return false;

  for (int x = 0; x < filter_windows.GetSize(); x ++)
  {
    bridgeState *bs = filter_windows.Get(x);
    if (bs->cur_parent != hwnd->m_oswindow) continue;

    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(bs->connection,
        xcb_query_tree(bs->connection, bs->native_w), NULL);
    if (tree)
    {
      const xcb_window_t *children = xcb_query_tree_children(tree);
      bool found = false;
      for (int i = 0; i < xcb_query_tree_children_length(tree); ++i)
        if (children[i] == xw) { found = true; break; }
      free(tree);
      if (found) return true;
    }
  }
  return false;
}

static Window hit_test_bridged_xw(HWND hwnd, int xpos, int ypos, Window *containerOut)
{
  if (WDL_NOT_NORMALLY(!hwnd || !hwnd->m_oswindow)) return false;
  POINT pt = { xpos, ypos };
  GdkDisplay *display = gdk_window_get_display((GdkWindow *)hwnd->m_oswindow);
  Window new_target = 0;
  for (int x = 0; !new_target && x < filter_windows.GetSize(); x ++)
  {
    bridgeState *bs = filter_windows.Get(x);
    if (bs->cur_parent != hwnd->m_oswindow) continue;
    if (!IsWindowVisible(bs->hwnd_child)) continue;

    RECT r;
    GetWindowRect_gdk(bs->hwnd_child,&r);
    if (!PtInRect(&r,pt)) continue;

    xcb_query_tree_reply_t *tree = xcb_query_tree_reply(bs->connection,
        xcb_query_tree(bs->connection, bs->native_w), NULL);
    if (!tree) continue;
    const xcb_window_t *children = xcb_query_tree_children(tree);
    for (int i = 0; !new_target && i < xcb_query_tree_children_length(tree); ++i)
    {
      int lx = 0, ly = 0;
      if (!swell_xcb_translate(bs->connection, tree->root, children[i], xpos, ypos, &lx, &ly)) continue;
      xcb_get_geometry_reply_t *geometry = xcb_get_geometry_reply(bs->connection,
          xcb_get_geometry(bs->connection, children[i]), NULL);
      const bool inside = geometry && lx >= 0 && ly >= 0 && lx < geometry->width && ly < geometry->height;
      free(geometry);
      if (!inside) continue;

      // make sure this window can do XdndAware
      xcb_get_property_reply_t *aware = xcb_get_property_reply(bs->connection,
          xcb_get_property(bs->connection, false, children[i],
              gdk_x11_get_xatom_by_name_for_display(display, "XdndAware"), XCB_ATOM_ATOM, 0, 1), NULL);
      if (aware && aware->format == 32 && aware->value_len)
      {
        // this would be where to check for XdndProxy and resolve it.
        new_target = children[i];
        *containerOut = bs->native_w;
      }
      free(aware);
    }
    free(tree);
  }
  return new_target;
}


static void run_drag_finish_abort()
{
  GdkWindow *window = (GdkWindow *)s_ddrop_forward_last_hwnd->m_oswindow;
  GdkDisplay *display = gdk_window_get_display(window);
  xcb_connection_t *connection = XGetXCBConnection(gdk_x11_display_get_xdisplay(display));
  xcb_client_message_event_t event = {};
  event.response_type = XCB_CLIENT_MESSAGE;
  event.window = s_ddrop_forward_last_source;
  event.type = gdk_x11_get_xatom_by_name_for_display(display, "XdndFinished");
  event.format = 32;
  event.data.data32[0] = GDK_WINDOW_XID(window);
  xcb_discard_reply(connection, xcb_send_event_checked(connection, false,
      s_ddrop_forward_last_source, 0, (const char*)&event).sequence);
  xcb_flush(connection);
}

static bool OnDragEventDelegate(GdkEvent *evt)
{

  // GDK sends drag events to the top level window
  // we need to check for bridged child windows and delegate the events to them

  // GDK_DRAG_ENTER -- position might not be available for these
  // GDK_DRAG_LEAVE

  // GDK_DRAG_MOTION
  // GDK_DROP_FINISHED
  // GDK_DROP_START

  HWND hwnd = swell_oswindow_to_hwnd(((GdkEventAny*)evt)->window);
  if (!hwnd) return false;
  GdkEventDND *e = (GdkEventDND *)evt;

  switch (evt->type)
  {
    case GDK_DRAG_LEAVE:
      if (s_ddrop_forward_last_hwnd && s_ddrop_forward_last_hwnd == hwnd)
      {
        if (s_ddrop_forward_last_target)
        {
          if (validate_bridged_xw_from_tlhwnd(s_ddrop_forward_last_hwnd,s_ddrop_forward_last_target))
            forward_x11_drag_message(GDK_DRAG_LEAVE, e, s_ddrop_forward_last_target, s_ddrop_forward_last_container);
        }
        else if (SWELL_DDrop_onDragLeave) SWELL_DDrop_onDragLeave();
        s_ddrop_forward_last_target = 0;
        s_ddrop_forward_last_container = s_ddrop_forward_last_source = 0;
        s_ddrop_forward_last_hwnd = NULL;
      }
    break;
    case GDK_DROP_FINISHED:
      // todo this handler probably needs revisiting
      if (s_ddrop_forward_last_target && validate_top_hwnd(s_ddrop_forward_last_hwnd))
      {
        if (validate_bridged_xw_from_tlhwnd(s_ddrop_forward_last_hwnd,s_ddrop_forward_last_target))
          forward_x11_drag_message(GDK_DRAG_LEAVE, e, s_ddrop_forward_last_target, s_ddrop_forward_last_container);
      }
      s_ddrop_forward_last_target = 0;
      s_ddrop_forward_last_container = s_ddrop_forward_last_source = 0;
      s_ddrop_forward_last_hwnd = NULL;
      if (SWELL_DDrop_onDragLeave) SWELL_DDrop_onDragLeave();
    break;
    case GDK_DRAG_ENTER:
      if (s_ddrop_forward_last_has_dropped &&
          s_ddrop_forward_last_source &&
          validate_top_hwnd(s_ddrop_forward_last_hwnd) &&
          s_ddrop_forward_last_hwnd->m_oswindow)
      {
#ifdef _DEBUG
        printf("swell-generic-gdk: sending XdndFinished in response to GDK_DRAG_ENTER after previous stale drag\n");
#endif
        run_drag_finish_abort();
      }
      s_ddrop_forward_last_has_dropped = false;

      if (s_ddrop_forward_last_hwnd != hwnd && validate_top_hwnd(s_ddrop_forward_last_hwnd))
      {
        if (s_ddrop_forward_last_target)
        {
          if (validate_bridged_xw_from_tlhwnd(s_ddrop_forward_last_hwnd,s_ddrop_forward_last_target))
            forward_x11_drag_message(GDK_DRAG_LEAVE, e, s_ddrop_forward_last_target, s_ddrop_forward_last_container);
        }
        else if (SWELL_DDrop_onDragLeave) SWELL_DDrop_onDragLeave();
      }
      s_ddrop_forward_last_hwnd = hwnd;
      s_ddrop_forward_last_container = s_ddrop_forward_last_source = 0;
      s_ddrop_forward_last_target = 0;
      // position info is not yet available, assume top level window will get it
      if (WDL_NORMALLY(hwnd) && WDL_NORMALLY(e->context))
      {
        gdk_drag_status(e->context,GDK_ACTION_COPY,e->time);
        notify_drag_enter((int)e->x_root, (int)e->y_root);
      }
    return true;
    case GDK_DRAG_MOTION:
      {
        s_ddrop_forward_last_has_dropped = false;

        Window newcontainer = 0;
        Window xw = hit_test_bridged_xw(hwnd, e->x_root, e->y_root, &newcontainer);
        if (xw)
        {
          if (!s_ddrop_forward_last_target)
          {
            if (SWELL_DDrop_onDragLeave) SWELL_DDrop_onDragLeave();
          }

          if (xw != s_ddrop_forward_last_target)
          {
            if (s_ddrop_forward_last_target && validate_top_hwnd(s_ddrop_forward_last_hwnd) && validate_bridged_xw_from_tlhwnd(s_ddrop_forward_last_hwnd,s_ddrop_forward_last_target))
              forward_x11_drag_message(GDK_DRAG_LEAVE, e, s_ddrop_forward_last_target, s_ddrop_forward_last_container);

            forward_x11_drag_message(GDK_DRAG_ENTER, e, xw, newcontainer);
          }
          s_ddrop_forward_last_target = xw;
          s_ddrop_forward_last_container = newcontainer;

          s_ddrop_forward_last_source = GDK_WINDOW_XID(gdk_drag_context_get_source_window(e->context));
          s_ddrop_forward_last_source_time = GetTickCount();
        }
        else
        {
          if (s_ddrop_forward_last_target)
          {
            if (validate_top_hwnd(s_ddrop_forward_last_hwnd) && validate_bridged_xw_from_tlhwnd(s_ddrop_forward_last_hwnd,s_ddrop_forward_last_target))
              forward_x11_drag_message(GDK_DRAG_LEAVE, e, s_ddrop_forward_last_target, s_ddrop_forward_last_container);
            s_ddrop_forward_last_target = 0;
            s_ddrop_forward_last_container = 0;
            s_ddrop_forward_last_source = 0;
            notify_drag_enter((int)e->x_root, (int)e->y_root);
          }
        }
        s_ddrop_forward_last_hwnd = hwnd;
        if (xw)
        {
          forward_x11_drag_message(GDK_DRAG_MOTION, e, xw, newcontainer);
        }
        else
        {
          gdk_drag_status(e->context,GDK_ACTION_COPY,e->time);
          if (SWELL_DDrop_onDragOver)
          {
            POINT pt = { (int)e->x_root, (int)e->y_root };
            SWELL_DDrop_onDragOver(pt);
          }
        }
      }
    break;
    case GDK_DROP_START:
      {
        if (hwnd && hwnd == s_ddrop_forward_last_hwnd && s_ddrop_forward_last_target)
        {
          if (WDL_NORMALLY(validate_bridged_xw_from_tlhwnd(hwnd,s_ddrop_forward_last_target)))
          {
            s_ddrop_forward_last_source_time = GetTickCount();
            s_ddrop_forward_last_has_dropped = true;
            forward_x11_drag_message(GDK_DROP_START, e, s_ddrop_forward_last_target, s_ddrop_forward_last_container);
            // do not clear forwarding state until a XdndFinished was sent, or timed out on motion
          }
        }
        else
        {
          GdkDragContext *ctx = e->context;
          if (ctx)
          {
            cleanup_dragctx();
            s_ddrop_hwnd = hwnd;
            s_ddrop_pt.x = (int)e->x_root;
            s_ddrop_pt.y = (int)e->y_root;
            s_ddrop_defer_finish = ctx;
            s_ddrop_defer_finish_until = GetTickCount();
            g_object_ref(s_ddrop_defer_finish);

            GdkAtom srca = gdk_drag_get_selection(ctx);
            gdk_selection_convert(e->window,srca,urilistatom(),e->time);
          }
        }
        if (SWELL_DDrop_onDragLeave) SWELL_DDrop_onDragLeave();
      }
    break;
    default: return false;
  }
  return false;
}


static const char * const bridge_class_name = "__swell_xbridgewndclass";

static bool want_key_embed_redirect(Display *disp, Window scan_id, Window *new_dest, int keycode, int modstate)
{
  for (int x=0;x<filter_windows.GetSize(); x++)
  {
    bridgeState *bs = filter_windows.Get(x);
    if (bs && bs->cur_parent &&
        (bs->cur_parent_xid == scan_id || bs->cur_parent_xid2 == scan_id) &&
        bs->native_disp == disp)
    {
      HWND foc = GetFocus();
      if (foc &&
          foc->m_classname &&
          !strcmp(foc->m_classname,bridge_class_name) &&
          foc->m_private_data == (INT_PTR)bs
          )
      {
        void *p = GetProp(foc,"SWELL_XBRIDGE_KBHOOK_CHECK");
        if (p)
        {
          foc->Retain();
          const bool handled = SendMessage(GetParent(foc),(int)(INT_PTR)p,keycode,modstate);
          const bool valid = !foc->m_hashaddestroy && foc->m_private_data == (INT_PTR)bs && GetFocus() == foc;
          foc->Release();
          if (handled || !valid) return false;
        }

        xcb_window_t child = get_x11_first_child(bs->connection, bs->native_w);
        if (child != bs->native_w)
        {
          *new_dest = child;
          return true;
        }
      }
    }
  }
  return false;
}

static GdkFilterReturn filterCreateShowProc(GdkXEvent *xev, GdkEvent *event, gpointer data)
{
  XEvent *xevent = (XEvent *)xev;
  if (WDL_NOT_NORMALLY(!xev)) return GDK_FILTER_CONTINUE;

  switch (xevent->type)
  {
    case KeyPress:
    case KeyRelease:
      {
        // only used if gdk_disable_multidevice() was called prior to gdk_init_ (maybe some env var too?)
        Window dest;
        Display *disp = xevent->xany.display;
        if (!xevent->xany.send_event &&
            want_key_embed_redirect(disp,xevent->xkey.window, &dest, xevent->xkey.keycode, xevent->xkey.state))
        {
          const XKeyEvent &src = xevent->xkey;
          xcb_key_press_event_t k = {};
          k.response_type = src.type;
          k.event = dest;
          k.root = src.root;
          k.child = src.subwindow;
          k.time = src.time;
          k.event_x = src.x; k.event_y = src.y;
          k.root_x = src.x_root; k.root_y = src.y_root;
          k.state = src.state;
          k.detail = src.keycode;
          k.same_screen = src.same_screen;
          xcb_connection_t *connection = XGetXCBConnection(disp);
          xcb_discard_reply(connection, xcb_send_event_checked(connection, false, dest, 0, (const char*)&k).sequence);
          xcb_flush(connection);
          return GDK_FILTER_REMOVE;
        }
        else if (xevent->xany.send_event)
        {
          Window scan_id = xevent->xkey.window;
          for (int x=0;x<filter_windows.GetSize(); x++)
          {
            bridgeState *bs = filter_windows.Get(x);
            if (bs && bs->native_disp == disp && bs->cur_parent_xid && bs->native_w == scan_id)
            {
              // redirect to the parent window for processing
              xevent->xkey.window = bs->cur_parent_xid;
              return GDK_FILTER_CONTINUE;
            }
          }
        }
      }
    break;
    case FocusIn:
      {
        // only used if gdk_disable_multidevice() was called prior to gdk_init_ (maybe some env var too?)
        Display *disp = xevent->xany.display;
        Window scan_id = xevent->xfocus.window;
        for (int x=0;x<filter_windows.GetSize(); x++)
        {
          bridgeState *bs = filter_windows.Get(x);
          if (bs && bs->cur_parent &&
              (bs->cur_parent_xid == scan_id || bs->cur_parent_xid2 == scan_id) &&
              bs->native_disp == disp)
          {
            POINT pt;
            GetCursorPos_gdk(&pt);
            RECT r;
            GetWindowRect_gdk(bs->hwnd_child,&r);
            if (PtInRect(&r,pt))
            {
              SetFocus(bs->hwnd_child);
              return GDK_FILTER_REMOVE;
            }
          }
        }
      }
    break;
    case GenericEvent:
      // XInput2
      {
        const xcb_query_extension_reply_t *xi = xcb_get_extension_data(
            XGetXCBConnection(xevent->xany.display), &xcb_input_id);
        if (!xi || !xi->present || xevent->xcookie.extension != xi->major_opcode) break;
        XIDeviceEvent *xievent = (XIDeviceEvent*)xevent->xcookie.data;
        if (!xevent->xany.send_event &&
            xievent &&
            (xievent->evtype == XI_KeyPress || xievent->evtype == XI_KeyRelease))
        {
          Window dest;
          Display *disp = xevent->xany.display;
          if (want_key_embed_redirect(disp,xievent->event, &dest, xievent->detail, xievent->mods.effective))
          {
            xcb_key_press_event_t k = {};
            k.response_type = xievent->evtype == XI_KeyPress ? XCB_KEY_PRESS : XCB_KEY_RELEASE;
            k.event = dest;
            k.root = xievent->root;
            k.child = xievent->child;
            k.time = xievent->time;
            k.event_x = xievent->event_x; k.event_y = xievent->event_y;
            k.root_x = xievent->root_x; k.root_y = xievent->root_y;
            k.state = xievent->mods.effective;
            k.detail = xievent->detail;
            k.same_screen = true;
            xcb_connection_t *connection = XGetXCBConnection(disp);
            xcb_discard_reply(connection, xcb_send_event_checked(connection, false, dest, 0, (const char*)&k).sequence);
            xcb_flush(connection);
            return GDK_FILTER_REMOVE;
          }
        }
        else if (xievent && xievent->evtype == XI_FocusIn)
        {
          Display *disp = xevent->xany.display;
          XIFocusInEvent *foc = (XIFocusInEvent *)xievent;
          Window scan_id = foc->event;
          for (int x=0;x<filter_windows.GetSize(); x++)
          {
            bridgeState *bs = filter_windows.Get(x);
            if (bs && bs->cur_parent &&
                (bs->cur_parent_xid == scan_id || bs->cur_parent_xid2 == scan_id) &&
                bs->native_disp == disp)
            {
              POINT pt = { (int) foc->root_x, (int) foc->root_y };
              RECT r;
              GetWindowRect_gdk(bs->hwnd_child,&r);
              if (PtInRect(&r,pt))
              {
                SetFocus(bs->hwnd_child);
                return GDK_FILTER_REMOVE;
              }
            }
          }
        }
      }
    break;
    case CreateNotify:
      {
        for (int x=0;x<filter_windows.GetSize(); x++)
        {
          bridgeState *bs = filter_windows.Get(x);
          if (bs && bs->native_w == xevent->xany.window && bs->native_disp == xevent->xany.display)
          {
            //gint w=0,hh=0;
            //gdk_window_get_geometry(bs->w,NULL,NULL,&w,&hh);
            xcb_discard_reply(bs->connection, xcb_map_window_checked(bs->connection, xevent->xcreatewindow.window).sequence);
            //XResizeWindow(bs->native_disp, xevent->xcreatewindow.window,w,hh);
            return GDK_FILTER_REMOVE;
          }
        }
      }
    break;
    case ClientMessage:
      if (s_ddrop_forward_last_container &&
          xevent->xany.window == s_ddrop_forward_last_container &&
          s_ddrop_forward_last_hwnd &&
          s_ddrop_forward_last_source &&
          (GetTickCount()-s_ddrop_forward_last_source_time) < 10000)
      {
        if (!validate_top_hwnd(s_ddrop_forward_last_hwnd) || !s_ddrop_forward_last_hwnd->m_oswindow)
        {
          s_ddrop_forward_last_hwnd = NULL;
          s_ddrop_forward_last_container = s_ddrop_forward_last_source = 0;
          s_ddrop_forward_last_target = 0;
          s_ddrop_forward_last_has_dropped = false;
          break;
        }
        GdkDisplay *display = gdk_window_get_display((GdkWindow *)s_ddrop_forward_last_hwnd->m_oswindow);
        xcb_connection_t *connection = XGetXCBConnection(xevent->xany.display);
        const bool fin = xevent->xclient.message_type == gdk_x11_get_xatom_by_name_for_display(display, "XdndFinished");
        bool eat = false;
        if (fin || xevent->xclient.message_type == gdk_x11_get_xatom_by_name_for_display(display, "XdndStatus"))
        {
          // these messages need to get passed back to the drag source with our top-level window as the target
          xcb_client_message_event_t reply = {};
          reply.response_type = XCB_CLIENT_MESSAGE;
          reply.window = s_ddrop_forward_last_source;
          reply.type = xevent->xclient.message_type;
          reply.format = 32;
          for (int i = 0; i < 5; ++i) reply.data.data32[i] = xevent->xclient.data.l[i];
          reply.data.data32[0] = GDK_WINDOW_XID((GdkWindow *)s_ddrop_forward_last_hwnd->m_oswindow);
          xcb_discard_reply(connection, xcb_send_event_checked(connection, false,
              s_ddrop_forward_last_source, 0, (const char*)&reply).sequence);
          xcb_flush(connection);
          eat = true;
        }
        if (fin)
        {
          // drag complete, clear relay container state
          s_ddrop_forward_last_target = 0;
          s_ddrop_forward_last_container = s_ddrop_forward_last_source = 0;
          s_ddrop_forward_last_hwnd = NULL;
        }
        if (eat) return GDK_FILTER_REMOVE;
      }
    break;
  }
  return GDK_FILTER_CONTINUE;
}

HWND SWELL_CreateXBridgeWindow_gdk(HWND viewpar, void **wref, const RECT *r)
{
  HWND hwnd = NULL;
  *wref = NULL;
  GdkWindow *ospar = NULL;
  HWND hpar = viewpar;
  while (hpar)
  {
    ospar = (GdkWindow *)hpar->m_oswindow;
    if (ospar) break;
    hpar = hpar->m_parent;
  }

  bool need_reparent=false;

  if (!ospar)
  {
    need_reparent = true;
    ospar = gdk_screen_get_root_window(gdk_screen_get_default());
  }

  Display *disp = gdk_x11_display_get_xdisplay(gdk_window_get_display(ospar));
  xcb_connection_t *connection = XGetXCBConnection(disp);
  xcb_window_t w = xcb_generate_id(connection);
  xcb_generic_error_t *error = xcb_request_check(connection,
      xcb_create_window_checked(connection, XCB_COPY_FROM_PARENT, w, GDK_WINDOW_XID(ospar), 0, 0,
          wdl_max(r->right-r->left,1), wdl_max(r->bottom-r->top,1), 0,
          XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL));
  if (error) { free(error); w = XCB_NONE; }
  GdkWindow *gdkw = w ? gdk_x11_window_foreign_new_for_display(gdk_display_get_default(),w) : NULL;

  hwnd = new HWND__(viewpar,0,r,NULL, true, xbridgeProc);
  bridgeState *bs = gdkw ? new bridgeState(need_reparent,gdkw,w,disp, ospar, hwnd) : NULL;
  hwnd->m_classname = bridge_class_name;
  hwnd->m_private_data = (INT_PTR) bs;
  if (gdkw)
  {
    *wref = (void *)(uintptr_t)w;

    const uint32_t events = XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE |
                            XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    xcb_change_window_attributes(connection, w, XCB_CW_EVENT_MASK, &events);
    xcb_flush(connection);

    static bool filt_add;
    if (!filt_add)
    {
      filt_add=true;
      gdk_window_add_filter(NULL, filterCreateShowProc, NULL);
    }
    SetTimer(hwnd,1,100,NULL);
    if (!need_reparent) SendMessage(hwnd,WM_SIZE,SIZE_RESTORED,0);
  }
  return hwnd;
}

struct dropSourceInfo {
  dropSourceInfo() 
  { 
    srclist=NULL; srccount=0; srcfn=NULL; callback=NULL; 
    state=0;
    dragctx=NULL;
  }
  ~dropSourceInfo() 
  { 
    free(srcfn); 
    if (dragctx)
    {
#if SWELL_TARGET_GDK == 3
      if (gdk_drag_drop_done) gdk_drag_drop_done(dragctx,state!=0);
#endif
      g_object_unref(dragctx);
    }
  }

  const char **srclist;
  int srccount;
  // or
  void (*callback)(const char *);
  char *srcfn;
  
  int state;

  GdkDragContext *dragctx;
};

static void encode_uri(WDL_FastString *s, const char *rd)
{
  while (*rd)
  {
    // unsure if UTF-8 chars should be urlencoded or allowed?
    if (*rd < 0 || (!isalnum_safe(*rd) && *rd != '-' && *rd != '_' && *rd != '.' && *rd != '/'))
    {
      char buf[8];
      snprintf(buf,sizeof(buf),"%%%02x",(int)(unsigned char)*rd);
      s->Append(buf);
    }
    else s->Append(rd,1);

    rd++;
  }
}


static LRESULT WINAPI dropSourceWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  dropSourceInfo *inf = (dropSourceInfo*)hwnd->m_private_data;
  switch (msg)
  {
    case WM_CREATE:
      if (!swell_dragsrc_osw)
      {
        GdkWindowAttr attr={0,};
        attr.title = (char *)"swell drag source";
        attr.event_mask = GDK_ALL_EVENTS_MASK;
        attr.wclass = GDK_INPUT_ONLY;
        attr.window_type = GDK_WINDOW_TOPLEVEL;
        swell_dragsrc_osw = gdk_window_new(NULL,&attr,0);
      }
      if (swell_dragsrc_osw)
      {
        GList *targets = g_list_append(NULL, urilistatom());
        inf->dragctx = gdk_drag_begin(swell_dragsrc_osw, targets);
        g_list_free(targets);
      }
      SetCapture(hwnd);
    break;
    case WM_MOUSEMOVE:
      if (inf->dragctx)
      {
        POINT p;
        GetCursorPos_gdk(&p);
        GdkWindow *w = NULL;
        GdkDragProtocol proto;
        gdk_drag_find_window_for_screen(inf->dragctx,NULL,gdk_screen_get_default(),p.x,p.y,&w,&proto);
        // todo: need to update gdk_drag_context_get_drag_window()
        // (or just SWELL_SetCursor() a drag and drop cursor)
        if (w) 
        {
          gdk_drag_motion(inf->dragctx,w,proto,p.x,p.y,GDK_ACTION_COPY,GDK_ACTION_COPY,GDK_CURRENT_TIME);
        }
      }
    break;
    case WM_LBUTTONUP:
      if (inf->dragctx && !inf->state)
      {
        inf->state=1;
        GdkAtom sel = gdk_drag_get_selection(inf->dragctx);
        if (sel) gdk_selection_owner_set(swell_dragsrc_osw,sel,GDK_CURRENT_TIME,TRUE);
        gdk_drag_drop(inf->dragctx,GDK_CURRENT_TIME);
        if (!sel)
        {
          sel = gdk_drag_get_selection(inf->dragctx);
          if (sel) gdk_selection_owner_set(swell_dragsrc_osw,sel,GDK_CURRENT_TIME,TRUE);
        }
        swell_dragsrc_timeout_start = GetTickCount();
        return 0;
      }
      ReleaseCapture();
    break;
    case WM_USER+100:
    if (wParam && lParam) 
    {
      GdkAtom *aOut = (GdkAtom *)lParam;
      GdkEventSelection *evt = (GdkEventSelection*)wParam;

      if (evt->target == urilistatom())
      {
        WDL_FastString s;
        if (inf->srclist && inf->srccount)
        {
          for (int x=0;x<inf->srccount;x++)
          {
            if (x) s.Append("\n");
            s.Append("file://");
            encode_uri(&s,inf->srclist[x]);
          }
        }
        else if (inf->callback && inf->srcfn && inf->state)
        {
          inf->callback(inf->srcfn);
          s.Append("file://");
          encode_uri(&s,inf->srcfn);
        }

        if (s.GetLength())
        {
          *aOut = evt->property;
#if SWELL_TARGET_GDK == 2
          GdkWindow *pw = gdk_window_lookup(evt->requestor);
          if (!pw) pw = gdk_window_foreign_new(evt->requestor);
#else
          GdkWindow *pw = evt->requestor;
#endif
          if (pw)
            gdk_property_change(pw,*aOut,evt->target,8, GDK_PROP_MODE_REPLACE,(guchar*)s.Get(),s.GetLength());
        }
        if (inf->state) ReleaseCapture();
      }
       
    }
    break;

  }
  return DefWindowProc(hwnd,msg,wParam,lParam);
}


void SWELL_InitiateDragDrop_gdk(HWND hwnd, RECT* srcrect, const char* srcfn, void (*callback)(const char* dropfn))
{
  if (hwnd) hwnd->Retain();
  const bool is_osw_cursor = s_last_setcursor_oswnd && swell_oswindow_from_hwnd(hwnd) == s_last_setcursor_oswnd;
  swell_dragsrc_fn = srcfn;
  dropSourceInfo info;
  info.srcfn = strdup(srcfn);
  info.callback = callback;
  RECT r={0,};
  HWND__ *h = new HWND__(NULL,0,&r,NULL,false,NULL,dropSourceWndProc, NULL);
  swell_dragsrc_timeout_start = 0;
  swell_dragsrc_hwnd=h;
  h->m_private_data = (INT_PTR) &info;
  dropSourceWndProc(h,WM_CREATE,0,0);
  while (GetCapture()==h && (!hwnd || !hwnd->m_hashaddestroy))
  {
    SWELL_RunMessageLoop();
    Sleep(10);
    if (swell_dragsrc_timeout_start && (GetTickCount()-swell_dragsrc_timeout_start) > 500) ReleaseCapture();
  }
  
  swell_dragsrc_hwnd=NULL;
  DestroyWindow(h);

  if (is_osw_cursor && hwnd && !hwnd->m_hashaddestroy && GetFocus() != hwnd)
  {
    GdkWindow *osw = (GdkWindow *)swell_oswindow_from_hwnd(hwnd);
    if (osw) gdk_window_set_cursor(osw,NULL);
  }
  swell_dragsrc_fn = NULL;
  if (hwnd) hwnd->Release();
}

// owner owns srclist, make copies here etc
void SWELL_InitiateDragDropOfFileList_gdk(HWND hwnd, RECT *srcrect, const char **srclist, int srccount, HICON icon)
{
  swell_dragsrc_fn = srccount>0 ? srclist[0] : NULL;
  if (hwnd) hwnd->Retain();
  const bool is_osw_cursor = s_last_setcursor_oswnd && swell_oswindow_from_hwnd(hwnd) == s_last_setcursor_oswnd;
  dropSourceInfo info;
  info.srclist = srclist;
  info.srccount = srccount;
  RECT r={0,};
  HWND__ *h = new HWND__(NULL,0,&r,NULL,false,NULL,dropSourceWndProc, NULL);
  swell_dragsrc_timeout_start = 0;
  swell_dragsrc_hwnd=h;
  h->m_private_data = (INT_PTR) &info;
  dropSourceWndProc(h,WM_CREATE,0,0);
  while (GetCapture()==h && (!hwnd || !hwnd->m_hashaddestroy))
  {
    SWELL_RunMessageLoop();
    Sleep(10);
    if (swell_dragsrc_timeout_start && (GetTickCount()-swell_dragsrc_timeout_start) > 500) ReleaseCapture();
  }
  
  swell_dragsrc_hwnd=NULL;
  DestroyWindow(h);

  if (is_osw_cursor && hwnd && !hwnd->m_hashaddestroy && GetFocus() != hwnd)
  {
    GdkWindow *osw = (GdkWindow *)swell_oswindow_from_hwnd(hwnd);
    if (osw) gdk_window_set_cursor(osw,NULL);
  }
  swell_dragsrc_fn = NULL;
  if (hwnd) hwnd->Release();
}

void SWELL_FinishDragDrop_gdk() { }


bool SWELL_IsCursorVisible_gdk()
{
  return s_cursor_vis_cnt>=0;
}


#ifdef SWELL_LICE_GDI
HCURSOR swell_create_bitmap_cursor_gdk(LICE_IBitmap *image, int hotspot_x, int hotspot_y)
{
  const int w = image->getWidth(), h = image->getHeight();
  GdkPixbuf *pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, w, h);
  if (!pixbuf) return NULL;
  unsigned char *dest = gdk_pixbuf_get_pixels(pixbuf);
  const int stride = gdk_pixbuf_get_rowstride(pixbuf);
  for (int y = 0; y < h; ++y)
  {
    const LICE_pixel *src = image->getBits() + (image->isFlipped() ? h-1-y : y) * image->getRowSpan();
    for (int x = 0; x < w; ++x)
    {
      dest[4*x] = LICE_GETR(src[x]);
      dest[4*x+1] = LICE_GETG(src[x]);
      dest[4*x+2] = LICE_GETB(src[x]);
      dest[4*x+3] = LICE_GETA(src[x]);
    }
    dest += stride;
  }
  GdkCursor *cursor = gdk_cursor_new_from_pixbuf(gdk_display_get_default(), pixbuf, hotspot_x, hotspot_y);
  g_object_unref(pixbuf);
  return (HCURSOR)cursor;
}
#endif

BOOL DestroyCursor_gdk(HCURSOR cursor)
{
  if (!cursor || cursor == s_last_setcursor || (s_cursor_vis_cnt < 0 && cursor == s_last_cursor))
    return FALSE;
#if SWELL_TARGET_GDK == 2
  gdk_cursor_unref((GdkCursor *)cursor);
#else
  g_object_unref(cursor);
#endif
  return TRUE;
}

void SWELL_SetCursor_gdk(HCURSOR curs)
{
  if (s_last_setcursor == curs && SWELL_focused_oswindow == s_last_setcursor_oswnd) return;

  s_last_setcursor=curs;
  s_last_setcursor_oswnd = (GdkWindow *)SWELL_focused_oswindow;
  if (SWELL_focused_oswindow)
  {
    gdk_window_set_cursor((GdkWindow *)SWELL_focused_oswindow,(GdkCursor *)curs);
#ifdef SWELL_TARGET_GDK_CURSORHACK
    if (GetCapture())
    {
      // workaround for a GDK behavior:
      // gdkwindow.c, gdk_window_set_cursor_internal() has a line:
      // >>> if (_gdk_window_event_parent_of (window, pointer_info->window_under_pointer))
      // this should also allow setting the cursor if window is in a "grabbing" state
      GdkDisplay *gdkdisp = gdk_display_get_default();
#if SWELL_TARGET_GDK == 2
      if (gdkdisp && gdk_display_get_window_at_pointer(gdkdisp,NULL,NULL) != SWELL_focused_oswindow)
#else
      GdkDevice *dev = gdk_device_manager_get_client_pointer(gdk_display_get_device_manager(gdkdisp));
      if (dev && gdk_device_get_window_at_position(dev,NULL,NULL) != SWELL_focused_oswindow)
#endif
      {
        Display *disp = gdk_x11_display_get_xdisplay(gdkdisp);
        Window wn =  GDK_WINDOW_XID((GdkWindow *)SWELL_focused_oswindow);
#if SWELL_TARGET_GDK == 2
        gint devid=2; // hardcoded default pointing device
#else
        gint devid = gdk_x11_device_get_id(dev);
#endif
        if (disp && wn)
        {
          xcb_connection_t *connection = XGetXCBConnection(disp);
          xcb_discard_reply(connection, xcb_input_xi_change_cursor_checked(connection,
              wn, curs ? gdk_x11_cursor_get_xcursor((GdkCursor*)curs) : XCB_NONE, devid).sequence);
          xcb_flush(connection);
        }
      }
    }
#endif // SWELL_TARGET_GDK_CURSORHACK
  }
}

HCURSOR SWELL_GetCursor_gdk()
{
  return s_last_setcursor;
}
HCURSOR SWELL_GetLastSetCursor_gdk()
{
  return s_last_setcursor;
}

int SWELL_ShowCursor_gdk(BOOL bShow)
{
  s_cursor_vis_cnt += (bShow?1:-1);
  if (s_cursor_vis_cnt==-1 && !bShow) 
  {
    gint x1, y1;
    #if SWELL_TARGET_GDK == 3
    GdkDevice *dev = gdk_device_manager_get_client_pointer (gdk_display_get_device_manager (gdk_display_get_default ()));
    gdk_device_get_position (dev, NULL, &x1, &y1);
    #else
    gdk_display_get_pointer(gdk_display_get_default(), NULL, &x1, &y1, NULL);
    #endif
    g_swell_mouse_relmode_curpos_x = x1;
    g_swell_mouse_relmode_curpos_y = y1;
    s_last_cursor = GetCursor();
    SWELL_SetCursor_gdk((HCURSOR)gdk_cursor_new_for_display(gdk_display_get_default(),GDK_BLANK_CURSOR));
    //g_swell_mouse_relmode=true;
  }
  if (s_cursor_vis_cnt==0 && bShow) 
  {
    SWELL_SetCursor_gdk(s_last_cursor);
    g_swell_mouse_relmode=false;
    if (!g_swell_touchptr)
    {
      #if SWELL_TARGET_GDK == 3
      gdk_device_warp(gdk_device_manager_get_client_pointer(gdk_display_get_device_manager(gdk_display_get_default())),
                     gdk_screen_get_default(),
                     g_swell_mouse_relmode_curpos_x, g_swell_mouse_relmode_curpos_y);
      #else
      gdk_display_warp_pointer(gdk_display_get_default(),gdk_screen_get_default(), g_swell_mouse_relmode_curpos_x, g_swell_mouse_relmode_curpos_y);
      #endif
    }
  }
  return s_cursor_vis_cnt;
}

BOOL SWELL_SetCursorPos_gdk(int X, int Y)
{  
  if (g_swell_mouse_relmode || g_swell_touchptr) return false;
 
  #if SWELL_TARGET_GDK == 3
  gdk_device_warp(gdk_device_manager_get_client_pointer(gdk_display_get_device_manager(gdk_display_get_default())),
                     gdk_screen_get_default(),
                     X, Y);
  #else
  gdk_display_warp_pointer(gdk_display_get_default(),gdk_screen_get_default(), X, Y);
  #endif
  return true;
}

static void getHotSpotForFile(const char *fn, POINT *pt)
{
  FILE *fp = WDL_fopenA(fn,"rb");
  if (!fp) return;
  unsigned char buf[32];
  if (fread(buf,1,6,fp)==6 && !buf[0] && !buf[1] && buf[2] == 2 && buf[3] == 0 && buf[4] == 1 && buf[5] == 0)
  {
    if (fread(buf,1,16,fp)==16)
    {
      pt->x = buf[4]|(buf[5]<<8);
      pt->y = buf[6]|(buf[7]<<8);
    }
  }
  fclose(fp);
}

HCURSOR SWELL_LoadCursorFromFile_gdk(const char *fn)
{
  GdkPixbuf *pb = gdk_pixbuf_new_from_file(fn,NULL);
  if (pb) 
  {
    POINT hs = {0,};
    getHotSpotForFile(fn,&hs);
    GdkCursor *curs = gdk_cursor_new_from_pixbuf(gdk_display_get_default(),pb,hs.x,hs.y);
    g_object_unref(pb);
    return (HCURSOR) curs;
  }
  return NULL;
}

HCURSOR SWELL_LoadCursor_gdk(const char *_idx)
{
  GdkCursorType def = GDK_LEFT_PTR;
  if (_idx == IDC_NO) def = GDK_PIRATE;
  else if (_idx == IDC_SIZENWSE) def = GDK_BOTTOM_LEFT_CORNER;
  else if (_idx == IDC_SIZENESW) def = GDK_BOTTOM_RIGHT_CORNER;
  else if (_idx == IDC_SIZEALL) def = GDK_FLEUR;
  else if (_idx == IDC_SIZEWE) def =  GDK_RIGHT_SIDE;
  else if (_idx == IDC_SIZENS) def = GDK_TOP_SIDE;
  else if (_idx == IDC_ARROW) def = GDK_LEFT_PTR;
  else if (_idx == IDC_HAND) def = GDK_HAND2;
  else if (_idx == IDC_UPARROW) def = GDK_CENTER_PTR;
  else if (_idx == IDC_IBEAM) def = GDK_XTERM;
  else 
  {
    SWELL_CursorResourceIndex *p = SWELL_curmodule_cursorresource_head;
    while (p)
    {
      if (p->resid == _idx)
      {
        if (p->cachedCursor) return p->cachedCursor;
        // todo: load from p->resname, into p->cachedCursor, p->hotspot
        char buf[1024];
        GetModuleFileName(NULL,buf,sizeof(buf));
        WDL_remove_filepart(buf);
        snprintf_append(buf,sizeof(buf),"/Resources/%s.cur",p->resname);
        GdkPixbuf *pb = gdk_pixbuf_new_from_file(buf,NULL);
        if (pb) 
        {
          getHotSpotForFile(buf,&p->hotspot);
          GdkCursor *curs = gdk_cursor_new_from_pixbuf(gdk_display_get_default(),pb,p->hotspot.x,p->hotspot.y);
          g_object_unref(pb);
          return (p->cachedCursor = (HCURSOR) curs);
        }
      }
      p=p->_next;
    }
  }

  HCURSOR hc= (HCURSOR)gdk_cursor_new_for_display(gdk_display_get_default(),def);

  return hc;
}

int SWELL_KeyToASCII_gdk(int wParam, int lParam, int *newflags)
{
  return 0;
}

void swell_scaling_init_gdk(bool no_auto_hidpi)
{
  #if SWELL_TARGET_GDK == 3

  if (!no_auto_hidpi && g_swell_ui_scale == 256 &&
      gdk_display_get_primary_monitor && gdk_monitor_get_scale_factor)
  {
    GdkDisplay *display = gdk_display_get_default();
    GdkMonitor *monitor = display ? gdk_display_get_primary_monitor(display) : NULL;
    if (monitor)
    {
      const int scale = gdk_monitor_get_scale_factor(monitor);
      if (scale > 1 && scale < 8) g_swell_ui_scale = scale*256;
    }
  }

  if (g_swell_ui_scale != 256 && gdk_x11_display_set_window_scale)
  {
    GdkDisplay *display = gdk_display_get_default();
    if (display) gdk_x11_display_set_window_scale(display,1);
  }
  #endif
}

BOOL EnumDisplayMonitors_gdk(HDC hdc,const LPRECT r,MONITORENUMPROC proc,LPARAM lParam)
{
  GdkScreen *defscr = gdk_screen_get_default();
  const int nmon = gdk_screen_get_n_monitors(defscr);
  for (int x = 0; x < nmon; x ++)
  {
    GdkRectangle rc={0,0,1024,1024};
    gdk_screen_get_monitor_geometry(defscr,x,&rc);
    RECT screen_rect, tmp = { rc.x, rc.y,rc.x+rc.width , rc.y+rc.height };
    if (r)
    {
      if (!IntersectRect(&screen_rect,r,&tmp))
        continue;
    }
    else
    {
      screen_rect = tmp;
    }

    if (!proc((HMONITOR)(INT_PTR) (x+1),hdc,&screen_rect,lParam)) break;
  }
  return TRUE;
}
BOOL GetMonitorInfo_gdk(HMONITOR hmon, void *inf)
{
  GdkScreen *defscr = gdk_screen_get_default();
  const int nmon = gdk_screen_get_n_monitors(defscr);
  const int monidx = ((int) (INT_PTR) hmon)-1;
  if (monidx<0 || monidx >= nmon) return FALSE;

  MONITORINFOEX *a = (MONITORINFOEX*)inf;
  if (a->cbSize < sizeof(MONITORINFO)) return FALSE;
  a->dwFlags = 0;
  GdkRectangle rc={0,0,1024,1024};
  gdk_screen_get_monitor_geometry(defscr,monidx,&rc);
  RECT tmp = { rc.x, rc.y,rc.x+rc.width , rc.y+rc.height };
  a->rcMonitor = a->rcWork = tmp;

  if (a->cbSize > sizeof(MONITORINFO))
  {
    const int maxlen = (int) (a->cbSize - sizeof(MONITORINFO));
    char *s = gdk_screen_get_monitor_plug_name(defscr,monidx);
    if (!s) return FALSE;
    lstrcpyn_safe(a->szDevice,s,maxlen);
    g_free(s);
  }

  return TRUE;
}



void SWELL_SetViewGL_gdk(HWND h, char wantGL)
{
  // only works for X bridge windows
  if (h && h->m_classname == bridge_class_name && h->m_private_data)
  {
    bridgeState *bs = (bridgeState*)h->m_private_data;
    if (wantGL && !bs->gl_ctx)
    {
      static GLint att[] = { GLX_RGBA, None };
      XVisualInfo* vi = glXChooseVisual(bs->native_disp, 0, att);
      if (vi)
      {
        bs->gl_ctx = glXCreateContext(bs->native_disp,vi,NULL,1);
        XFree(vi);
      }
    }
    else if (!wantGL && bs->gl_ctx)
    {
      if (s_last_gl_ctx == bs)
      {
        glXMakeCurrent(bs->native_disp,None, NULL);
        s_last_gl_ctx = NULL;
      }

      glXDestroyContext(bs->native_disp,bs->gl_ctx);
      bs->gl_ctx = NULL;
    }
  }
}

bool SWELL_GetViewGL_gdk(HWND h)
{
  return h && h->m_classname == bridge_class_name && h->m_private_data &&
    ((bridgeState*)h->m_private_data)->gl_ctx != NULL;
}

bool SWELL_SetGLContextToView_gdk(HWND h)
{
  if (h)
  {
    if (h->m_classname == bridge_class_name && h->m_private_data)
    {
      bridgeState *bs = (bridgeState*)h->m_private_data;
      if (bs->gl_ctx)
      {
        if (!glXMakeCurrent(bs->native_disp, bs->native_w, bs->gl_ctx)) return false;
        s_last_gl_ctx = bs;
        return true;
      }
    }
    return false;
  }

  if (s_last_gl_ctx)
  {
    glXMakeCurrent(s_last_gl_ctx->native_disp,None, NULL);
    s_last_gl_ctx = NULL;
  }
  return true;
}

void *SWELL_GetOSWindow_gdk(HWND hwnd, const char *type)
{
  if (hwnd && !strcmp(type,"GdkWindow")) return hwnd->m_oswindow;
  return NULL;
}

void *SWELL_GetOSEvent_gdk(const char *type)
{
  return !strcmp(type,"GdkEvent") ? s_cur_evt : NULL;
}

void swell_oswindow_prevent_screensaver_gdk(bool prev, const char *desc)
{
  static GDBusProxy *s_ss_prox;
  static char s_ss_mode;
  enum { SS_MODE_FD=0, SS_MODE_XFCE, NUM_SS_MODES } ;

  if (s_ss_mode < NUM_SS_MODES && !!s_ss_prox != prev)
  {
    static unsigned int s_ss_cookie;
again:
    const char *ident = s_ss_mode==SS_MODE_XFCE ? "org.xfce.ScreenSaver" : "org.freedesktop.ScreenSaver";
    if (!s_ss_prox && prev)
    {
      s_ss_prox = g_dbus_proxy_new_for_bus_sync(G_BUS_TYPE_SESSION,
          G_DBUS_PROXY_FLAGS_NONE, NULL,
          ident,
          s_ss_mode==SS_MODE_XFCE ? "/org/xfce/ScreenSaver" : "/org/freedesktop/ScreenSaver",
          ident,
          NULL, NULL);
      if (!s_ss_prox && ++s_ss_mode < NUM_SS_MODES) goto again; // g_dbus_proxy_new_for_bus_sync() should always succeed, though, even if not supported interface
    }

    if (s_ss_prox)
    {
      GVariant *result = g_dbus_proxy_call_sync(s_ss_prox,
                            prev ? "Inhibit" : "UnInhibit",
                            prev ? g_variant_new("(ss)", desc?desc:"swell app", "running") : g_variant_new("(u)", s_ss_cookie),
                            G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);

      if (prev)
      {
        if (!result)
        {
#ifdef _DEBUG
          printf("swell-generic-gdk: dbus call of %s.Inhibit failed\n", ident);
#endif
          if (++s_ss_mode < NUM_SS_MODES)
          {
            g_object_unref(s_ss_prox);
            s_ss_prox = NULL;
            goto again;
          }
        }
        else
        {
          g_variant_get(result, "(u)", &s_ss_cookie);
        }
      }
      else
      {
        s_ss_cookie = 0;
        g_object_unref(s_ss_prox);
        s_ss_prox = NULL;
      }

      if (result) g_variant_unref(result);
    }
  }
}


#endif
#endif
