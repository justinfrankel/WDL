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

#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>

template<size_t N>
static bool load_libraries(const char *feature, const char *const (&libraries)[N],
    const char *const *symbols, void **addresses)
{
  void *handles[N] = {};
  bool loaded = true;
  for (size_t i = 0; i < N; ++i)
  {
    handles[i] = dlopen(libraries[i], RTLD_LAZY | RTLD_GLOBAL);
    if (!handles[i])
    {
      fprintf(stderr, "SWELL: Missing %s for %s support (%s)\n", libraries[i], feature, dlerror());
      loaded = false;
    }
    for (; *symbols; ++symbols, ++addresses)
    {
      if (!handles[i]) continue;
      const bool optional = **symbols == '?';
      *addresses = dlsym(handles[i], optional ? *symbols + 1 : *symbols);
      if (!*addresses && !optional)
      {
        fprintf(stderr, "SWELL: Missing %s in %s for %s support\n", *symbols, libraries[i], feature);
        loaded = false;
      }
    }
    ++symbols;
  }
  if (!loaded)
    for (size_t i = N; i > 0; --i)
      if (handles[i - 1]) dlclose(handles[i - 1]);
  return loaded;
}
