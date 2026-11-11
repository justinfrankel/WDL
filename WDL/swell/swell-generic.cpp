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
#include "swell-internal.h"
#include "swell-dlggen.h"
#include "swell-platform.h"
#ifdef SWELL_TARGET_GDK
#include "../mutex.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SWELL_PLATFORM_ADDRESS(ret, name, args, call) name##_headless,
static const SWELL_Platform headless_platform = {
  "headless",
  SWELL_PLATFORM_API(SWELL_PLATFORM_ADDRESS)
  SWELL_PLATFORM_BITMAP_API(SWELL_PLATFORM_ADDRESS)
};
#undef SWELL_PLATFORM_ADDRESS

#ifdef SWELL_TARGET_GDK
#define SWELL_PLATFORM_ADDRESS(ret, name, args, call) name##_gdk,
static const SWELL_Platform gdk_platform = {
  "x11",
  SWELL_PLATFORM_API(SWELL_PLATFORM_ADDRESS)
  SWELL_PLATFORM_BITMAP_API(SWELL_PLATFORM_ADDRESS)
};
#undef SWELL_PLATFORM_ADDRESS
#ifdef SWELL_TARGET_WAYLAND
#define SWELL_PLATFORM_ADDRESS(ret, name, args, call) name##_wayland,
static const SWELL_Platform wayland_platform = {
  "wayland",
  SWELL_PLATFORM_API(SWELL_PLATFORM_ADDRESS)
  SWELL_PLATFORM_BITMAP_API(SWELL_PLATFORM_ADDRESS)
};
#undef SWELL_PLATFORM_ADDRESS

static bool prefer_wayland()
{
  const char *display = getenv("WAYLAND_DISPLAY");
  const char *socket = getenv("WAYLAND_SOCKET");
  const bool available = (display && *display) || (socket && *socket);
  const char *backend = getenv("GDK_BACKEND");
  if (!backend || !*backend) return available;
  while (*backend)
  {
    const char *end = strchr(backend, ',');
    const size_t len = end ? (size_t)(end - backend) : strlen(backend);
    if (len == 3 && !memcmp(backend, "x11", 3)) return false;
    if (len == 7 && !memcmp(backend, "wayland", 7)) return true;
    if (len == 1 && *backend == '*') return available;
    if (!end) break;
    backend = end + 1;
  }
  return false;
}
#endif

static const SWELL_Platform *active_platform;
#endif

static const SWELL_Platform *init_platform(int *argc, char ***argv)
{
#ifdef SWELL_TARGET_GDK
  static WDL_Mutex mutex;
  WDL_MutexLock lock(&mutex);
  static const SWELL_Platform *platform;
  if (platform) return platform;

  const char *headless = getenv("SWELL_HEADLESS");
  if (headless && atoi(headless)) platform = &headless_platform;
  else
  {
#ifdef SWELL_TARGET_WAYLAND
    platform = &wayland_platform;
    if (!prefer_wayland() || !swell_wayland_init())
#endif
    {
      platform = &gdk_platform;
      if (!swell_gdk_init(argc, argv)) platform = &headless_platform;
    }
  }
  __atomic_store_n(&active_platform, platform, __ATOMIC_RELEASE);
#else
  const SWELL_Platform *platform = &headless_platform;
#endif
  fprintf(stderr, "SWELL: Selected %s backend\n", platform->name);
  return platform;
}

static const SWELL_Platform *get_platform(int *argc = NULL, char ***argv = NULL)
{
#ifdef SWELL_TARGET_GDK
  const SWELL_Platform *platform = __atomic_load_n(&active_platform, __ATOMIC_ACQUIRE);
  return platform ? platform : init_platform(argc, argv);
#else
  static const SWELL_Platform *const platform = init_platform(argc, argv);
  return platform;
#endif
}

void SWELL_initargs(int *argc, char ***argv)
{
  get_platform(argc, argv);
}

SWELL_CursorResourceIndex *SWELL_curmodule_cursorresource_head;

void SWELL_Register_Cursor_Resource(const char *id, const char *name, int x, int y)
{
  SWELL_CursorResourceIndex *r = (SWELL_CursorResourceIndex *)calloc(1, sizeof(*r));
  if (!r) return;
  r->resid = id;
  r->resname = name;
  r->hotspot.x = x;
  r->hotspot.y = y;
  r->_next = SWELL_curmodule_cursorresource_head;
  SWELL_curmodule_cursorresource_head = r;
}

bool swell_platform_is_wayland()
{
#ifdef SWELL_TARGET_WAYLAND
  return get_platform() == &wayland_platform;
#else
  return false;
#endif
}

bool SWELL_load_gtk()
{
#if defined(SWELL_SUPPORT_GTK) || defined(SWELL_TARGET_WAYLAND)
  return get_platform() != &headless_platform && SWELL_load_gtk_gdk();
#else
  return false;
#endif
}

#define SWELL_PLATFORM_WRAPPER(ret, name, args, call) \
  ret name args { return get_platform()->name call; }
SWELL_PLATFORM_API(SWELL_PLATFORM_WRAPPER)
SWELL_PLATFORM_BITMAP_API(SWELL_PLATFORM_WRAPPER)
#undef SWELL_PLATFORM_WRAPPER
#endif
