# use make 
# or make NOGDK=1
# or make DEBUG=1 
# etc

ARCH := $(shell uname -m)
UNAME_S := $(shell uname -s)

ifeq ($(ARCH), aarch64)
  ifeq ($(shell $(CC) -dumpmachine | cut -f 1 -d -), arm)
    # helper for armv7l userspace on aarch64 cpu
    ARCH := armv7l
  endif
endif

PKG_CONFIG = pkg-config
IMPORT_DIR := build/imports

COMPILER=GCC

CFLAGS = -pipe -fvisibility=hidden -fno-math-errno -fPIC -DPIC -Wall -Wshadow -Wno-unused-function -Wno-multichar -Wtype-limits -Wno-unused-value -fstrict-aliasing

CFLAGS += -DSWELL_MAKING_DYLIB

ifeq ($(UNAME_S),Darwin)
  CFLAGS += -Wno-unused-private-field -DSWELL_FORCE_GENERIC
  DLL_EXT=.dylib
  COMPILER=CLANG
else
  DLL_EXT=.so
  CFLAGS += -D_FILE_OFFSET_BITS=64
endif

ifeq ($(COMPILER),CLANG)
  CC = clang
  CXX = clang++
endif

ifeq ($(COMPILER),ICC)
  CC = icc
  CXX = icpc
  CFLAGS += -D__PURE_SYS_C99_HEADERS__
else
  CFLAGS +=  -Wno-unused-result
endif

ifeq ($(COMPILER),GCC)
  GCC_VER := $(shell $(CXX) --version|head -n 1| sed 's/.* \([0-9][0-9]*\)[.].*/\1/' )
  GCC_GT_11 := $(shell [ "$(GCC_VER)" -gt 11 ] && echo true )
  ifeq ($(GCC_GT_11),true)
    # false positive in gcc 12/13
    CFLAGS += -Wno-dangling-pointer
  endif
endif

ifdef DISALLOW_WARNINGS
  CFLAGS += -Werror
endif
ifndef DEPRECATED_WARNINGS
  CFLAGS +=  -Wno-deprecated-declarations
endif

ifeq ($(ARCH),arm64)
  CFLAGS += -fsigned-char
else
  ifneq ($(filter arm%,$(ARCH)),)
    CFLAGS += -fsigned-char -marm
  endif
  ifeq ($(ARCH),aarch64)
    CFLAGS += -fsigned-char
  endif
endif

ifeq ($(COMPILER),CLANG)
  CFLAGS += -Wbitwise-instead-of-logical
endif

ifdef DEBUG
CFLAGS += -O0 -g -D_DEBUG
else
CFLAGS += -O2 -DNDEBUG
  ifdef DEBUG_INFO
    CFLAGS += -g
  else
    ifneq ($(COMPILER),CLANG)
      CFLAGS += -s
    endif
  endif
endif

LINKEXTRA =  -lpthread -ldl 


EXTRA_OBJS = 




vpath %.cpp .. ../lice 

SWELL_OBJS = swell.o swell-ini.o swell-miscdlg-generic.o swell-wnd-generic.o \
             swell-menu-generic.o swell-kb-generic.o swell-dlg-generic.o \
             swell-gdi-generic.o swell-misc-generic.o swell-gdi-lice.o \
             swell-generic.o swell-generic-headless.o swell-generic-gdk.o \
             swell-appstub-generic.o swell-modstub-generic.o 

LICE_OBJS = lice.o  lice_arc.o lice_colorspace.o lice_line.o lice_text.o \
            lice_textnew.o lice_ico.o lice_bmp.o

OBJS = $(SWELL_OBJS)

ifndef NOGDK
  ifdef GDK2
    CFLAGS += -DSWELL_TARGET_GDK=2 $(shell $(PKG_CONFIG) --cflags gdk-2.0)
  else
    ifdef WAYLAND
      WAYLAND_PACKAGES := 'wayland-client >= 1.22' 'wayland-server >= 1.22' wayland-cursor wayland-egl xkbcommon 'glib-2.0 >= 2.68' gio-2.0 gio-unix-2.0 \
        cairo libdecor-0 epoxy egl xcb-keysyms xcb-randr xcb-damage \
        xcb-shape xcb-composite xcb-ewmh xcb-xtest xcb-record \
        xcb-xfixes xcb-xkb xcb-image xcb-renderutil xcb-res
      ifneq ($(MAKECMDGOALS),clean)
        WAYLAND_PROTOCOLS_DIR := $(shell $(PKG_CONFIG) --variable=pkgdatadir 'wayland-protocols >= 1.45')
        ifeq ($(WAYLAND_PROTOCOLS_DIR),)
          $(error Wayland support requires wayland-protocols >= 1.45)
        endif
        CFLAGS := $(CFLAGS) -DSWELL_TARGET_WAYLAND $(shell $(PKG_CONFIG) --cflags $(WAYLAND_PACKAGES))
        ifneq ($(filter-out 0,$(.SHELLSTATUS)),)
          $(error Failed to get Wayland compiler flags from $(PKG_CONFIG))
        endif
      endif
      WAYLAND_OBJS += swell-generic-wayland.o swell-xwayland-bridge.o swell-wayland-delegate.o
      SWELL_OBJS += $(WAYLAND_OBJS) wayland-core-protocol.o
      WAYLAND_SCANNER ?= wayland-scanner
      WAYLAND_PROTOCOLS := xdg-shell text-input-unstable-v3 xdg-activation-v1 xdg-dialog-v1 xdg-toplevel-drag-v1 viewporter fractional-scale-v1 xdg-output-unstable-v1 xdg-decoration-unstable-v1 cursor-shape-v1 pointer-warp-v1 pointer-constraints-unstable-v1 relative-pointer-unstable-v1 tablet-unstable-v2 linux-dmabuf-v1 linux-drm-syncobj-v1
      SWELL_OBJS += $(addsuffix -protocol.o,$(WAYLAND_PROTOCOLS))
    endif
    ifndef SWELL_GDK_ONLY
      CFLAGS += -DSWELL_TARGET_GDK=3 $(shell $(PKG_CONFIG) --cflags gtk+-3.0) -DSWELL_SUPPORT_GTK
    else
      CFLAGS += -DSWELL_TARGET_GDK=3 $(shell $(PKG_CONFIG) --cflags gdk-3.0)
    endif
  endif
  CFLAGS += -DSWELL_RUNTIME_IMPORTS -DSWELL_LICE_GDI -I$(IMPORT_DIR) -iquote .
  CFLAGS += $(shell $(PKG_CONFIG) --cflags x11-xcb xcb-icccm xcb-xinput gio-2.0 cairo gdk-pixbuf-2.0 pango gl)
  OBJS += $(LICE_OBJS)

  ifndef NOFREETYPE
    CFLAGS += -DSWELL_FREETYPE $(shell $(PKG_CONFIG) --cflags freetype2)
    ifndef NOFONTCONFIG
      CFLAGS += -DSWELL_FONTCONFIG $(shell $(PKG_CONFIG) --cflags fontconfig)
    endif
  endif
endif

CXXFLAGS = $(CFLAGS)

default: libSwell$(DLL_EXT)

.PHONY: clean 

SWELL_HEADERS=swell-platform.h swell-dlggen.h swell-gdi-internalpool.h swell-menugen.h swell-types.h swell-functions.h swell-internal.h

$(IMPORT_DIR):
	mkdir -p $@

.PHONY: force-imports
$(IMPORT_DIR)/%-imports.h: imports/%.imports imports/generate.awk force-imports | $(IMPORT_DIR)
	$(CC) $(CFLAGS) -E -P -x c $< -o $@.i
	awk -v group=$* -f imports/generate.awk $@.i > $@.tmp
	cmp -s $@.tmp $@ || mv $@.tmp $@
	$(RM) $@.i $@.tmp

$(IMPORT_DIR)/xwayland-imports.h: CFLAGS += -imacros glib.h
swell-xwayland-bridge.o: $(IMPORT_DIR)/xwayland-imports.h
ifndef NOGDK
swell-generic-gdk.o: swell-dynload.h $(IMPORT_DIR)/gdk-imports.h
swell-gdi-lice.o: swell-dynload.h $(IMPORT_DIR)/pixbuf-imports.h
ifndef NOFREETYPE
swell-gdi-lice.o: $(IMPORT_DIR)/fonts-imports.h
endif
endif
swell.o swell-generic.o swell-generic-gdk.o swell-generic-headless.o: $(SWELL_HEADERS)
swell-ini.o: $(SWELL_HEADERS)
swell-wnd-generic.o: $(SWELL_HEADERS)
swell-dlg-generic.o: $(SWELL_HEADERS)
swell-menu-generic.o: $(SWELL_HEADERS)
swell-misc-generic.o: $(SWELL_HEADERS)
swell-gdi-generic.o: $(SWELL_HEADERS)
swell-gdi-lice.o: $(SWELL_HEADERS)
swell-kb-generic.o: $(SWELL_HEADERS)
swell-miscdlg-generic.o: $(SWELL_HEADERS)
swell-generic-gdk.o: $(SWELL_HEADERS)
swell-modstub-generic.o: $(SWELL_HEADERS)
swell-appstub-generic.o: $(SWELL_HEADERS)

libSwell$(DLL_EXT): $(OBJS)
	$(CXX) -shared -o $@ $(CFLAGS) $(LFLAGS) $^ $(LINKEXTRA)

test: $(OBJS) test.o
	$(CXX) -o test $(CFLAGS) $(LFLAGS) $^ $(LINKEXTRA)

libSwell.colortheme: swell-gdi-generic.cpp $(SWELL_HEADERS)
	$(CXX) $(CFLAGS) -o make-theme -DSWELL__MAKE_THEME swell-gdi-generic.cpp -lpthread
	./make-theme > libSwell.colortheme

IMPORT_HEADERS = $(patsubst imports/%.imports,$(IMPORT_DIR)/%-imports.h,$(wildcard imports/*.imports))

clean: 
	-rm -f -- $(OBJS) libSwell$(DLL_EXT) make-theme libSwell.colortheme wayland-core-protocol.c xdg-output-unstable-v1-server-protocol.h $(addsuffix -client-protocol.h,$(WAYLAND_PROTOCOLS)) $(addsuffix -protocol.c,$(WAYLAND_PROTOCOLS))
	$(RM) $(IMPORT_HEADERS) $(IMPORT_HEADERS:%=%.i) $(IMPORT_HEADERS:%=%.tmp)

ifdef WAYLAND
ifndef NOGDK
ifndef GDK2
$(WAYLAND_OBJS): CXXFLAGS += -std=c++17
$(WAYLAND_OBJS): $(SWELL_HEADERS) swell-dynload.h swell-wayland.h swell-xwayland-bridge.h \
  $(IMPORT_DIR)/wlclient-imports.h $(IMPORT_DIR)/wayland-imports.h $(addsuffix -client-protocol.h,$(WAYLAND_PROTOCOLS))
swell-wayland-delegate.o: $(IMPORT_DIR)/wlserver-imports.h xdg-output-unstable-v1-server-protocol.h
linux-dmabuf-v1-client-protocol.h linux-dmabuf-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/stable/linux-dmabuf/linux-dmabuf-v1.xml
linux-drm-syncobj-v1-client-protocol.h linux-drm-syncobj-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml
wayland-core-protocol.c: $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-client)/wayland.xml
xdg-shell-client-protocol.h xdg-shell-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/stable/xdg-shell/xdg-shell.xml
text-input-unstable-v3-client-protocol.h text-input-unstable-v3-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/unstable/text-input/text-input-unstable-v3.xml
xdg-activation-v1-client-protocol.h xdg-activation-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/xdg-activation/xdg-activation-v1.xml
xdg-dialog-v1-client-protocol.h xdg-dialog-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/xdg-dialog/xdg-dialog-v1.xml
xdg-toplevel-drag-v1-client-protocol.h xdg-toplevel-drag-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/xdg-toplevel-drag/xdg-toplevel-drag-v1.xml
viewporter-client-protocol.h viewporter-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/stable/viewporter/viewporter.xml
fractional-scale-v1-client-protocol.h fractional-scale-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/fractional-scale/fractional-scale-v1.xml
xdg-output-unstable-v1-server-protocol.h xdg-output-unstable-v1-client-protocol.h xdg-output-unstable-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/unstable/xdg-output/xdg-output-unstable-v1.xml
xdg-decoration-unstable-v1-client-protocol.h xdg-decoration-unstable-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
cursor-shape-v1-client-protocol.h cursor-shape-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/cursor-shape/cursor-shape-v1.xml
pointer-warp-v1-client-protocol.h pointer-warp-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/pointer-warp/pointer-warp-v1.xml
pointer-constraints-unstable-v1-client-protocol.h pointer-constraints-unstable-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
relative-pointer-unstable-v1-client-protocol.h relative-pointer-unstable-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/unstable/relative-pointer/relative-pointer-unstable-v1.xml
tablet-unstable-v2-client-protocol.h tablet-unstable-v2-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/unstable/tablet/tablet-unstable-v2.xml
%-server-protocol.h:
	$(WAYLAND_SCANNER) server-header $< $@
%-client-protocol.h:
	$(WAYLAND_SCANNER) client-header $< $@
%-protocol.c:
	$(WAYLAND_SCANNER) private-code $< $@
%-protocol.o: %-protocol.c
	$(CC) $(CFLAGS) -c -o $@ $<
endif
endif
endif
